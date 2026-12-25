/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==================
#include "component.h"
#include "../../animation/animation_evaluate.h"
#include "../../animation/strand_hair.h"
#include "../../math/matrix.h"
#include "../../math/quaternion.h"
#include "../../math/vector3.h"
#include "../../rhi/vertex.h"
#include <string>
#include <vector>
//=============================

namespace spartan
{
    class Mesh;
    class Render;
    struct Skeleton;
    struct AnimationClip;

    // limbs a script can pin to a target, a hand on a steering wheel or a foot on a pedal
    enum class IkLimb : uint8_t
    {
        HandLeft,
        HandRight,
        FootLeft,
        FootRight,
        Count
    };

    // what the fingers do away from the wheel
    enum class HandPose : uint8_t
    {
        None,
        Press, // the index finger points, the rest are folded away
        Pinch, // thumb and index hold a knob between them
        Count
    };

    class Animator : public Component
    {
    public:
        Animator(Entity* entity);
        ~Animator();

        static void BeginSkinningBatch();
        static void FlushSkinningBatch();

        void Initialize() override;
        void Tick() override;
        void Remove() override;
        void Stop() override;

        bool Play(const std::string& clip_name);
        bool PlayAtPhase(const std::string& clip_name, float phase);
        void Pause();
        void Resume();
        bool IsPlaying() const { return m_playing; }

        float GetSpeed() const { return m_speed; }
        void SetSpeed(float speed) { m_speed = speed; }
        // the playing clip's clock, a script that sets it every frame with the speed at zero drives the clip by hand
        float GetTime() const { return m_time; }
        void SetTime(float seconds);
        float GetClipDuration(const std::string& name);

        bool GetLoop() const { return m_loop; }
        void SetLoop(bool loop) { m_loop = loop; }

        float GetBlendDuration() const { return m_blend_duration; }
        void SetBlendDuration(float seconds)
        {
            m_blend_duration = seconds < 0.0f ? 0.0f : seconds;
        }

        const std::string& GetCurrentClip() const { return m_current_clip; }

        bool GetFootIkEnabled() const { return m_foot_ik_enabled; }
        void SetFootIkEnabled(bool enabled) { m_foot_ik_enabled = enabled; }

        float GetFootIkWeight() const { return m_foot_ik_weight; }
        void SetFootIkWeight(float weight)
        {
            m_foot_ik_weight = weight < 0.0f ? 0.0f : (weight > 1.0f ? 1.0f : weight);
        }

        // raise entity by this so bind-pose soles sit on the ground, any model
        float GetFootIkGroundOffset();

        // lowest probed height, including the swinging foot
        bool HasFootIkSupportGround() const { return m_foot_ik_has_support; }
        float GetFootIkSupportGroundY() const { return m_foot_ik_support_ground_y; }

        // limb ik: the hand or foot goes to a position and takes a rotation given in this entity's space, the
        // space the skeleton lives in, so a character parented to a moving car reaches for things on it without
        // a frame of lag. the rotation is the end joint's own. a target holds until it is set again, weight 0
        // hands the limb back to the clip, and without a pole the elbow or knee keeps the clip's bend plane
        void SetLimbIk(IkLimb limb, const math::Vector3& position, const math::Quaternion& rotation, float weight);
        void SetLimbIkPole(IkLimb limb, const math::Vector3& pole);
        // how far an arm lets go of the clip's elbow and hangs from the shoulder instead: the elbow down and out, folding the
        // only way an elbow does, the forearm turning along with the wrist. it needs a t-pose with the palms down
        void SetArmRelax(IkLimb limb, float relax);
        // rim_radius is the local radius of curvature across the fingers, in metres.
        void SetHandGrip(IkLimb limb, float tube_radius, float closure, float weight, float rim_radius = 0.165f);
        // over whatever the clip or a grip does with the fingers
        void SetHandPose(IkLimb limb, HandPose pose, float weight);
        // the point of that pose that touches things, from the wrist in the bind pose's axes
        math::Vector3 GetHandPoseContact(IkLimb limb, HandPose pose);
        void ClearLimbIk();
        float GetLimbIkWeight(IkLimb limb) const { return m_limb_ik[static_cast<size_t>(limb)].weight; }

        // a joint of the pose last evaluated, in this entity's space, the bind pose before anything played
        math::Vector3 GetJointPosition(const std::string& name);
        math::Quaternion GetJointRotation(const std::string& name);

        // ragdoll / external drivers push local matrices and keep skinning alive
        const Skeleton* GetSkeleton() const;
        const std::vector<math::Matrix>& GetCurrentLocalPose() const { return m_last_local_matrices; }
        void SetExternalPose(const std::vector<math::Matrix>& local_pose);
        void ClearExternalPose();
        bool IsExternalPoseActive() const { return m_external_pose_active; }

        // restore bind joint entities and mesh skin, used when leaving play or ragdoll
        void ApplyBindPose();
        void SetSkinInactiveBindPose(bool enabled) { m_skin_inactive_bind_pose = enabled; }

        // bone entities mirror the skeleton into the scene graph so the editor and attachment
        // code can see it, skinning itself runs off matrices, so crowds turn this off and save
        // both the entities and the per frame transform writes
        void SetBoneEntitiesEnabled(bool enabled);
        bool GetBoneEntitiesEnabled() const { return m_bone_entities_enabled; }

        // eye + head/neck look-at tracking (world-space target; eyes lead fast, head follows smoothly)
        void SetLookAtTarget(const math::Vector3& world_target, float weight = 1.0f);
        void ClearLookAtTarget();
        float GetLookAtWeight() const { return m_look_at_target_weight; }

        // facial emotion presets ("neutral", "happy", "focused", "surprised", "stern", "skeptical") + procedural talking
        void SetEmotion(const std::string& emotion_name, float intensity = 1.0f);
        const std::string& GetEmotion() const { return m_emotion_name; }
        void SetEmotionWeight(float intensity);
        float GetEmotionWeight() const { return m_emotion_intensity; }
        void SetTalking(bool enabled) { m_talking_enabled = enabled; }
        bool IsTalking() const { return m_talking_enabled; }
        void SetProceduralEyesEnabled(bool enabled) { m_procedural_eyes_enabled = enabled; }
        bool GetProceduralEyesEnabled() const { return m_procedural_eyes_enabled; }
        void SetClothEnabled(bool enabled) { m_cloth_enabled = enabled; }
        bool GetClothEnabled() const { return m_cloth_enabled; }
        void SetClothExposure(float exposure) { m_cloth_exposure = exposure; }
        void SetMinSkinInterval(uint32_t interval) { m_min_skin_interval = interval > 0 ? interval : 1u; }
        uint32_t GetMinSkinInterval() const { return m_min_skin_interval; }

        // strand-based hair groom simulation (guide strands + XPBD physics + parallel camera-facing ribbons)
        void SetStrandHairEnabled(bool enabled)
        {
            // A cached player can survive Stop(), which removes the transient groom.
            // Re-run the shared face/groom binding pass on the next enable.
            if (enabled && !m_strand_hair.IsEnabled() && !m_strand_hair.IsBuilt())
                m_eye_state.built_mesh = nullptr;
            m_strand_hair.SetEnabled(enabled);
        }
        bool GetStrandHairEnabled() const { return m_strand_hair.IsEnabled(); }
        // Bodies placed after skinning must publish world bounds and the groom at their final transform.
        void SetLatePlacement(bool late) { m_late_placement = late; }
        void FinalizePlacement();
        void SetHairGravity(float scale) { m_strand_hair.SetGravityScale(scale); }
        float GetHairGravity() const { return m_strand_hair.GetGravityScale(); }
        void SetHairWindResponse(float response) { m_strand_hair.SetWindResponse(response); }
        float GetHairWindResponse() const { return m_strand_hair.GetWindResponse(); }
        void SetHairStiffness(float stiffness) { m_strand_hair.SetStiffness(stiffness); }
        float GetHairStiffness() const { return m_strand_hair.GetStiffness(); }
        void SetHairWetness(float wetness) { m_strand_hair.SetWetness(wetness); }
        float GetHairWetness() const { return m_strand_hair.GetWetness(); }
        void SetHairColor(const math::Vector3& linear_color) { m_strand_hair.SetHairColor(linear_color); }
        const math::Vector3& GetHairColor() const { return m_strand_hair.GetHairColor(); }
        uint32_t GetHairStrandCount() const { return m_strand_hair.GetStrandCount(); }
        uint32_t GetHairGuideCount() const { return m_strand_hair.GetGuideCount(); }

    private:
        struct FootIkLeg
        {
            int32_t thigh = -1;
            int32_t calf  = -1;
            int32_t foot  = -1;
            int32_t ball  = -1;
            // bind-pose knee bend in model space, pole when the animated leg is too straight to tell
            math::Vector3 knee_pole_bind = math::Vector3(0.0f, 0.0f, -1.0f);
            // where the kneecap faces, in thigh space, so it follows the clip's hip rotation
            math::Vector3 kneecap_thigh_local = math::Vector3(0.0f, 0.0f, -1.0f);
            bool has_kneecap = false;
            // ankle height above the sole with the foot flat, the clip lifting past it is a swing
            float ankle_height = 0.11f;
            // the ik only adds the height difference between the clip floor and the real ground under
            // the foot, on flat ground that is zero and the clip plays untouched, so heel strike, toe
            // off and stride all keep their authored timing
            float smooth_lift = 0.0f;
            // ground under the sole, smoothed in world space so the root climbing a step never drags a
            // planted foot with it
            float smooth_ground_y_world = 0.0f;
            float ground_velocity = 0.0f;
            float bend_correction = 0.0f;
            float previous_bend = 0.0f;
            math::Vector3 previous_ankle = math::Vector3::Zero;
            math::Vector3 previous_sole = math::Vector3::Zero;
            // 0..1, how planted the clip has this foot, read off its height not off a ray
            float smooth_plant = 0.0f;
            // world space, converted to model space per frame so turning never tilts the sole
            math::Vector3 smooth_normal = math::Vector3::Up;
            // clip foot position plus the smoothed lift, sampled before the pelvis moves
            math::Vector3 target_model = math::Vector3::Zero;
            math::Vector3 normal_model = math::Vector3::Up;
            float ground_y_world = 0.0f;
            bool ground_hit = false;
            bool has_smooth = false;
        };
        struct LimbIk
        {
            int32_t upper = -1;
            int32_t lower = -1;
            int32_t end   = -1;
            math::Vector3 position    = math::Vector3::Zero;
            math::Quaternion rotation = math::Quaternion::Identity;
            math::Vector3 pole        = math::Vector3::Zero;
            float weight  = 0.0f;
            float relax   = 0.0f;
            bool has_pole = false;
        };
        struct HandGrip
        {
            struct Joint
            {
                int32_t index = -1;
                math::Quaternion closed = math::Quaternion::Identity;
            };
            Joint joints[15];
            const Skeleton* skeleton = nullptr;
            int32_t wrist = -1;
            float tube_radius = 0.0f;
            float rim_radius = 0.0f;
            float closure = 0.0f;
            float weight = 0.0f;
        };
        void BuildHandGrip(const Skeleton& skeleton, HandGrip& grip, bool left);
        struct HandGesture
        {
            HandGrip::Joint joints[15];
            math::Vector3 contact    = math::Vector3::Zero;
            const Skeleton* skeleton = nullptr;
            HandPose pose            = HandPose::None;
            float weight             = 0.0f;
        };
        HandGesture* BuildHandPose(IkLimb limb, HandPose pose);
        HandGesture m_gestures[2];
        HandGrip m_grips[2];
        int32_t m_grip_spine = -1;
        struct BindEntityPose
        {
            math::Vector3 position = math::Vector3::Zero;
            math::Quaternion rotation = math::Quaternion::Identity;
            math::Vector3 scale = math::Vector3::One;
        };

        struct HandAttach
        {
            Entity* hand = nullptr;
            Entity* original_parent = nullptr;
            BindEntityPose original_local;
            bool attached = false;
        };

        void CaptureBindPose();
        void ResolveJointEntities(const Skeleton& skeleton);
        void AttachHandsToArms();
        void RestoreHands();
        void RestoreBindEntityPoses();
        void EnsureDynamicBlas(Mesh* mesh);
        void MarkBlasNeedsRefit(Mesh* mesh);
        void PublishPoseBounds(Mesh* mesh);
        void StepStrandHair();
        const std::vector<Render*>& ResolveSkinRenders(Mesh* mesh);
        bool IsSkinDue(Mesh* mesh);
        void ApplyHierarchy(
            const Skeleton& skeleton,
            const std::vector<math::Matrix>& local_matrices
        );
        void SkinFromLocalPose(
            Mesh* mesh,
            const Skeleton& skeleton,
            const std::vector<math::Matrix>& local_matrices,
            bool sample_clip = false
        );
        void ResolveFootIkJoints(const Skeleton& skeleton);
        void ApplyFootIk(
            const Skeleton& skeleton,
            std::vector<math::Matrix>& local_matrices
        );
        void UpdateFootIkLegTarget(
            const std::vector<math::Matrix>& globals,
            FootIkLeg& leg,
            const math::Matrix& model_to_world,
            const math::Matrix& world_to_model,
            Entity* ignore_entity
        );
        bool SolveFootIkLeg(
            const Skeleton& skeleton,
            std::vector<math::Matrix>& local_matrices,
            const std::vector<math::Matrix>& globals,
            FootIkLeg& leg
        );
        void ResolveLimbIkJoints(const Skeleton& skeleton);
        void RelaxArm(const Skeleton& skeleton, std::vector<math::Matrix>& local_matrices, const LimbIk& arm, const math::Vector3& pole);
        void ApplyLimbIk(
            const Skeleton& skeleton,
            std::vector<math::Matrix>& local_matrices
        );
        struct ClothConstraint
        {
            uint32_t a = 0;
            uint32_t b = 0;
            float rest_length = 0.0f;
        };

        struct ClothCapsuleSpec
        {
            int32_t joint_a = -1;
            int32_t joint_b = -1;
            math::Vector3 offset_a = math::Vector3::Zero;
            math::Vector3 offset_b = math::Vector3::Zero;
            float radius = 0.08f;
        };

        struct ClothVertexBinding
        {
            uint32_t vertex;
            uint32_t first;
            uint32_t end;
        };

        struct ClothInfluence
        {
            uint32_t particle;
            float weight;
            float du;
            float dv;
        };

        struct ClothSurface
        {
            uint32_t sub_mesh_index = std::numeric_limits<uint32_t>::max();
            uint32_t vertex_offset = 0;
            uint32_t vertex_count = 0;
            bool shirt = false;
            std::vector<ClothVertexBinding> vertex_bindings;
            std::vector<ClothInfluence> influences;
            std::vector<uint32_t> particle_rep_vertex;
            std::vector<uint32_t> free_particles;
            std::vector<math::Vector3> positions;
            std::vector<math::Vector3> prev_positions;
            std::vector<math::Vector3> skinned_positions;
            std::vector<math::Vector3> skinned_normals;
            std::vector<math::Vector3> displacements;
            std::vector<float> inv_mass;
            std::vector<float> max_distance;
            std::vector<float> anim_drive;
            std::vector<ClothConstraint> stretch_constraints;
            std::vector<ClothConstraint> bend_constraints;
            std::vector<float> posed_stretch_lengths;
            std::vector<float> posed_bend_lengths;
            bool settled = false;
        };

        struct SkinnedClothState
        {
            const Mesh* built_mesh = nullptr;
            std::vector<ClothSurface> surfaces;
            std::vector<ClothCapsuleSpec> capsules;
            uint32_t torso_capsules = 0;
            math::Matrix cached_world = math::Matrix::Identity;
            math::Matrix prev_world = math::Matrix::Identity;
            bool has_prev_world = false;
            float time = 0.0f;
        };

        struct EyelidVertex
        {
            uint32_t vertex_index = 0;
            uint8_t eye_side = 0; // 0 = left, 1 = right
            float upper_weight = 0.0f;
            float lower_weight = 0.0f;
        };

        struct FacialVertex
        {
            uint32_t vertex_index = 0;
            float brow_inner_l     = 0.0f;
            float brow_inner_r     = 0.0f;
            float brow_outer_l     = 0.0f;
            float brow_outer_r     = 0.0f;
            float cheek_l          = 0.0f;
            float cheek_r          = 0.0f;
            float mouth_corner_l   = 0.0f;
            float mouth_corner_r   = 0.0f;
            float upper_lip        = 0.0f;
            float lower_lip        = 0.0f;
            float jaw              = 0.0f;
            float nose_flare       = 0.0f;
            float side_sign        = 0.0f; // -1 left side, +1 right side along eye_right
            // Precomputed anatomical dynamic wrinkle fields (displacement + normal crease slopes)
            float forehead_ridge   = 0.0f; // horizontal brow-raise forehead lines
            float forehead_slope   = 0.0f;
            float glabella_ridge   = 0.0f; // vertical "11" frown lines between brows
            float glabella_slope   = 0.0f;
            float crows_feet_slope = 0.0f; // outer-eye squint/smile crinkles
            float nasolabial_ridge = 0.0f; // diagonal nostril-to-mouth smile fold
            float nasolabial_slope = 0.0f;
            uint8_t is_teeth       = 0;
        };

        struct HairWindVertex
        {
            uint32_t vertex_index = 0;
            float sway_weight     = 0.0f;
            float phase           = 0.0f;
        };

        struct FacialRigPose
        {
            float brow_inner_l = 0.0f; // +up, -down/furrow
            float brow_inner_r = 0.0f;
            float brow_outer_l = 0.0f;
            float brow_outer_r = 0.0f;
            float brow_knit    = 0.0f; // pulls inner brows together toward glabella
            float eye_squint   = 0.0f; // narrows lids / Duchenne lower-lid crinkle
            float eye_widen    = 0.0f; // lifts upper lid wide
            float cheek_raise  = 0.0f; // lifts & plumps cheeks
            float smile_l      = 0.0f; // +up/out smile, -down frown
            float smile_r      = 0.0f;
            float lip_press    = 0.0f; // firms/compresses lips
            float lip_round    = 0.0f; // narrows & protrudes lips forward for "oo"/"oh" vowels
            float jaw_open     = 0.0f; // lowers jaw & lower lip
            float nose_scrunch = 0.0f; // subtle bridge/nostril tension
            float head_tilt    = 0.0f; // subtle expressive head roll (radians)
            float head_pitch   = 0.0f; // subtle expressive chin lift/tuck (radians)
        };

        struct ProceduralEyeState
        {
            const Mesh* built_mesh = nullptr;
            int32_t head_joint = -1;
            math::Vector3 eye_center_l = math::Vector3::Zero;
            math::Vector3 eye_center_r = math::Vector3::Zero;
            math::Vector3 eye_right = math::Vector3::Right;
            math::Vector3 eye_up = math::Vector3::Up;
            math::Vector3 eye_forward = math::Vector3::Forward;
            float eye_radius = 0.012f;
            float half_ipd = 0.0315f;
            std::vector<uint32_t> left_eye_vertices;
            std::vector<uint32_t> right_eye_vertices;
            std::vector<EyelidVertex> eyelid_vertices;
            std::vector<FacialVertex> facial_vertices;
            std::vector<HairWindVertex> hair_wind_vertices;
            bool valid = false;

            // Live animation state (organic blink + natural human saccades + look-at + emotion blend)
            float blink_timer = 1.6f;
            float blink_phase = -1.0f; // < 0 means eyes open; [0..duration] means blinking
            float blink_duration = 0.185f;
            bool pending_double_blink = false;
            float gaze_timer = 1.1f;
            float gaze_yaw = 0.0f;
            float gaze_pitch = 0.0f;
            float gaze_start_yaw = 0.0f;
            float gaze_start_pitch = 0.0f;
            float gaze_target_yaw = 0.0f;
            float gaze_target_pitch = 0.0f;
            float gaze_move_t = 1.0f;
            float gaze_move_duration = 0.075f;
            float look_eye_yaw = 0.0f;
            float look_eye_pitch = 0.0f;
            float prev_look_eye_yaw = 0.0f;
            FacialRigPose current_face;
            uint32_t rng_state = 0x5A17E3u;
            float clock = 0.0f;
        };

        void ResolveLookAtJoints(const Skeleton& skeleton);
        void ApplyLookAt(const Skeleton& skeleton, std::vector<math::Matrix>& local_matrices, float delta_time);
        static FacialRigPose EvaluateEmotionPreset(const std::string& emotion_name, float intensity);
        void ResolveSkinnedCloth(Mesh* mesh, const Skeleton& skeleton);
        void StepSkinnedCloth(Mesh* mesh, const Skeleton& skeleton, float delta_time);
        void ResetSkinnedCloth();
        void ResolveProceduralEyes(Mesh* mesh, const Skeleton& skeleton);
        void StepProceduralEyes(Mesh* mesh, const Skeleton& skeleton, float delta_time);
        void ResetProceduralEyes();
        void UpdateActiveSections(Mesh* mesh, const SkeletalMeshBinding& binding);
        void RestoreSkippedSections(Mesh* mesh, const SkeletalMeshBinding& binding);
        void PublishSkinnedVertices(Mesh* mesh);
        bool IsSubMeshActive(const SkeletalMeshBinding& binding, uint32_t sub_mesh_index) const;
        bool ResolveJointGlobal(const std::string& name, math::Matrix& out_global);
        int32_t FindJointIndex(const Skeleton& skeleton, const std::string& name) const;
        Mesh* ResolveMesh();
        Entity* FindJointEntity(Entity* parent, const std::string& name) const;
        Entity* FindJointByName(const Skeleton& skeleton, const std::string& name) const;
        bool AttachHand(Entity* hand, Entity* arm, HandAttach& out_attach);

        Mesh* m_mesh = nullptr;
        std::vector<RHI_Vertex_PosTexNorTan> m_bind_vertices;
        std::vector<animation_evaluate::SkinBindSection> m_skin_bind_cache;
        std::vector<RHI_Vertex_PosTexNorTan> m_skinned_vertices;
        std::vector<math::Matrix> m_global_matrices;
        std::vector<math::Matrix> m_skin_matrices;
        std::vector<Entity*> m_joint_entities;
        std::vector<BindEntityPose> m_bind_entity_poses;
        HandAttach m_hand_l;
        HandAttach m_hand_r;
        std::string m_current_clip;
        std::string m_initial_clip;
        int32_t m_clip_index = -1;
        float m_time              = 0.0f;
        float m_blend_duration    = 0.2f;
        float m_speed             = 1.0f;
        bool m_playing            = false;
        bool m_loop               = true;
        bool m_edit_pose_applied  = false;
        bool m_bind_captured = false;
        bool m_bone_entities_enabled = true;
        bool m_joints_resolved = false;
        bool m_joints_resolve_attempted = false;
        bool m_hands_attached = false;
        bool m_hands_attach_attempted = false;
        bool m_dynamic_blas_ready = false;
        // renders drawing the skinned mesh, resolved once per mesh and checked by id before use
        std::vector<uint64_t> m_skin_render_ids;
        std::vector<Render*> m_skin_renders;
        const Mesh* m_skin_renders_mesh = nullptr;
        bool m_skin_published = false;
        bool m_skin_inactive_bind_pose = true;
        bool m_foot_ik_enabled = false;
        bool m_foot_ik_resolved = false;
        float m_foot_ik_weight = 1.0f;
        // eased master weight, toggling ik must not pop the feet on takeoff and landing
        float m_foot_ik_blend = 0.0f;
        float m_foot_ik_ground_offset = 0.0f;
        float m_foot_ik_pelvis_offset = 0.0f;
        // last root position, the pelvis offset absorbs root height changes so the body stays continuous
        math::Vector3 m_foot_ik_root_previous = math::Vector3::Zero;
        bool m_foot_ik_root_previous_valid = false;
        float m_foot_ik_support_ground_y = 0.0f;
        bool m_foot_ik_has_support = false;
        FootIkLeg m_foot_ik_l;
        FootIkLeg m_foot_ik_r;
        LimbIk m_limb_ik[static_cast<size_t>(IkLimb::Count)];
        bool m_limb_ik_resolved = false;
        std::vector<math::Matrix> m_last_local_matrices;
        // animation layer only, sampled and inertialized but before foot ik. transitions blend this
        // layer, ik is a post process with its own smoothing and re-applies every frame, so folding
        // it into the transition source would count it twice
        std::vector<math::Matrix> m_anim_pose;
        std::vector<math::Matrix> m_anim_pose_previous;
        std::vector<math::Matrix> m_external_local_matrices;
        // per frame scratch, kept alive so the tick and the ik never touch the heap
        std::vector<math::Matrix> m_tick_locals;
        std::vector<math::Matrix> m_ik_globals;
        animation_evaluate::PoseInertializer m_inertializer;
        bool m_external_pose_active = false;
        SkinnedClothState m_cloth_state;
        bool m_cloth_enabled = true;
        float m_cloth_exposure = 1.0f;
        float m_cloth_dt = 0.0f;
        ProceduralEyeState m_eye_state;
        bool m_procedural_eyes_enabled = true;
        std::vector<uint8_t> m_active_sections;
        std::vector<math::Matrix> m_last_excluded_global_matrices;
        std::vector<uint8_t> m_last_skinned_sections;
        Mesh* m_last_skinned_mesh = nullptr;
        Mesh* m_section_bones_mesh = nullptr;
        std::vector<std::vector<uint16_t>> m_section_used_bones;
        std::vector<std::vector<math::Matrix>> m_section_last_matrices;
        std::vector<uint8_t> m_section_published;
        uint32_t m_min_skin_interval = 1;
        bool m_excluded_sections_due = false;
        bool m_eyes_active = true;

        // look-at + emotion state
        bool m_look_at_resolved = false;
        int32_t m_look_at_head_joint = -1;
        int32_t m_look_at_neck_joint = -1;
        int32_t m_look_at_spine_joint = -1;
        math::Vector3 m_look_at_target = math::Vector3::Zero;
        float m_look_at_target_weight = 0.0f;
        float m_look_at_blend = 0.0f;
        float m_look_at_head_yaw = 0.0f;
        float m_look_at_head_pitch = 0.0f;
        float m_look_at_head_roll = 0.0f;
        math::Matrix m_cached_world_matrix = math::Matrix::Identity;
        std::string m_emotion_name = "neutral";
        float m_emotion_intensity = 1.0f;
        bool m_talking_enabled = false;
        StrandHair m_strand_hair;
        bool m_late_placement = false;
    };
}
