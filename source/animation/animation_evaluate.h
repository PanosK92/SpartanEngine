/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==================
#include "../math/matrix.h"
#include "../rhi/vertex.h"
#include <cstddef>
#include <vector>
//=============================

namespace spartan
{
    struct AnimationClip;
    struct Skeleton;
    struct SkeletalMeshBinding;
    struct SkeletalVertexInfluence;

    namespace animation_evaluate
    {
        // build the clip's bone to channel lookup if it is missing. sampling calls this itself, but
        // the table is written into the clip, so call it on the main thread before sampling a clip
        // from worker threads
        void EnsureSampleIndex(const AnimationClip& clip);

        // sample clip into joint local matrices (bind for unanimated joints)
        // loop=false holds the last frame past the end instead of wrapping to the start, a one shot
        // clip that wraps mid crossfade blends out of its first frame and snaps
        bool SampleLocals(
            const AnimationClip& clip,
            const Skeleton& skeleton,
            float time_seconds,
            std::vector<math::Matrix>& out_local_matrices,
            bool loop = true
        );

        // inertialization
        //
        // a transition records the difference between the pose already on screen and where the new
        // clip starts, then decays that difference to zero on top of the live clip. the outgoing
        // clip is never sampled again, so nothing freezes, and because the difference is measured
        // against whatever was displayed, a transition taken mid transition is just another
        // difference, no special case. matches position and velocity, so joints do not kink
        class PoseInertializer
        {
        public:
            void Reset();
            bool IsActive() const { return m_active; }

            // src is the pose displayed last frame, src_previous the frame before it (may be empty
            // on a first transition, that only costs velocity matching). dst is the incoming clip at
            // its start, dst_next the same clip one displayed frame later
            void Transition(
                const std::vector<math::Matrix>& src,
                const std::vector<math::Matrix>& src_previous,
                const std::vector<math::Matrix>& dst,
                const std::vector<math::Matrix>& dst_next,
                float delta_time
            );

            // decay the stored difference and add it on top of pose, in place
            void Apply(std::vector<math::Matrix>& pose, float delta_time, float halflife);

        private:
            struct JointOffset
            {
                math::Vector3 position          = math::Vector3::Zero;
                math::Vector3 position_velocity = math::Vector3::Zero;
                // scaled angle axis, a rotation decays as a plain vector in this form
                math::Vector3 rotation          = math::Vector3::Zero;
                math::Vector3 rotation_velocity = math::Vector3::Zero;
            };

            std::vector<JointOffset> m_offsets;
            bool m_active = false;
        };

        // Bind vertices and influences are immutable for the lifetime of the
        // cache. Clear it on recapture or any in-place edit to the binding.
        struct SkinBindVertex
        {
            math::Vector3 position;
            math::Vector3 normal;
            math::Vector3 tangent;
        };

        struct SkinBindSection
        {
            uint32_t vertex_input_offset = 0;
            std::vector<SkinBindVertex> vertices;
            // Keep this byte separate so the decoded vertex needs no padding.
            std::vector<uint8_t> influence_counts;
            const SkeletalVertexInfluence* influences = nullptr;
            std::size_t bone_limit = 0;
            uint32_t rigid_bone = UINT32_MAX;
            math::Matrix rigid_pose;
        };

        // skin with skin = global * inverse(bind_global), bind pose is identity
        bool SkinMesh(
            const SkeletalMeshBinding& binding,
            const std::vector<math::Matrix>& global_matrices,
            const std::vector<math::Matrix>& bind_inverse_global_matrices,
            const std::vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
            std::vector<RHI_Vertex_PosTexNorTan>& out_vertices,
            std::vector<math::Matrix>& skin_matrices,
            const std::vector<uint8_t>* active_sections = nullptr,
            std::vector<SkinBindSection>* bind_cache = nullptr
        );
    }
}
