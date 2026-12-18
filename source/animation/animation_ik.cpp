/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "animation_ik.h"
#include "skeleton.h"
#include <algorithm>
#include <cmath>
//================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr float k_epsilon = 1.0e-5f;

        Matrix make_trs(const Vector3& t, const Quaternion& r, const Vector3& s)
        {
            return Matrix(t, r, s);
        }

        Matrix to_local(const Matrix& global, const Matrix& parent_global)
        {
            return global * parent_global.Inverted();
        }
    }

    namespace animation_ik
    {
        bool SolveTwoBone(
            const Skeleton& skeleton,
            vector<Matrix>& local_matrices,
            const uint32_t root_index,
            const uint32_t mid_index,
            const uint32_t end_index,
            const Vector3& target_model,
            const Vector3& pole_model,
            const float weight
        )
        {
            if (weight <= 0.0f ||
                local_matrices.size() != skeleton.joint_count ||
                root_index >= skeleton.joint_count ||
                mid_index >= skeleton.joint_count ||
                end_index >= skeleton.joint_count)
            {
                return false;
            }

            const float w = clamp(weight, 0.0f, 1.0f);

            vector<Matrix> globals(skeleton.joint_count);
            skeleton.ComputeGlobalPose(local_matrices, globals);

            const Vector3 root_pos = globals[root_index].GetTranslation();
            const Vector3 mid_pos  = globals[mid_index].GetTranslation();
            const Vector3 end_pos  = globals[end_index].GetTranslation();

            const float len_upper = (mid_pos - root_pos).Length();
            const float len_lower = (end_pos - mid_pos).Length();
            if (len_upper < k_epsilon || len_lower < k_epsilon)
            {
                return false;
            }

            Vector3 to_target = target_model - root_pos;
            float len_target = to_target.Length();
            if (len_target < k_epsilon)
            {
                return false;
            }

            const float max_reach = len_upper + len_lower - k_epsilon;
            const float min_reach = fabsf(len_upper - len_lower) + k_epsilon;
            len_target = clamp(len_target, min_reach, max_reach);
            const Vector3 to_target_dir = to_target.Normalized();
            const Vector3 clamped_target = root_pos + to_target_dir * len_target;

            Vector3 plane_n = (clamped_target - root_pos).Cross(pole_model - root_pos);
            if (plane_n.LengthSquared() < k_epsilon)
            {
                plane_n = (clamped_target - root_pos).Cross(mid_pos - root_pos);
            }
            if (plane_n.LengthSquared() < k_epsilon)
            {
                plane_n = (clamped_target - root_pos).Cross(Vector3::Up);
            }
            if (plane_n.LengthSquared() < k_epsilon)
            {
                return false;
            }
            plane_n.Normalize();

            const float cos_a = clamp(
                (len_upper * len_upper + len_target * len_target - len_lower * len_lower) /
                    (2.0f * len_upper * len_target),
                -1.0f,
                1.0f
            );
            const float sin_a = sqrtf(max(0.0f, 1.0f - cos_a * cos_a));
            Vector3 bend_dir = plane_n.Cross(to_target_dir).Normalized();

            // always bend toward the pole, never follow a flipped animated knee
            Vector3 pole_off = pole_model - root_pos;
            pole_off = pole_off - to_target_dir * pole_off.Dot(to_target_dir);
            if (pole_off.LengthSquared() > k_epsilon && bend_dir.Dot(pole_off) < 0.0f)
            {
                bend_dir = -bend_dir;
            }

            const Vector3 ik_mid =
                root_pos + to_target_dir * (cos_a * len_upper) + bend_dir * (sin_a * len_upper);

            const Vector3 blended_mid = Vector3::Lerp(mid_pos, ik_mid, w);
            const Vector3 blended_end = Vector3::Lerp(end_pos, clamped_target, w);

            const Vector3 old_upper = (mid_pos - root_pos).Normalized();
            const Vector3 new_upper = (blended_mid - root_pos).Normalized();
            const Quaternion swing = Quaternion::FromRotation(old_upper, new_upper);

            // the knee is a hinge, a bare swing leaves the thigh twisted off the new bend plane and the
            // calf then bends sideways out of the joint. twist the thigh about itself so the clip's hinge
            // axis lands on the solved one
            Quaternion twist = Quaternion::Identity;
            {
                const Vector3 old_hinge = (mid_pos - root_pos).Cross(end_pos - mid_pos);
                const Vector3 new_hinge = (blended_mid - root_pos).Cross(blended_end - blended_mid);
                // a near straight clip knee has no reliable hinge, trust it only as it clearly bends
                const float old_sin = old_hinge.Length() / (len_upper * len_lower);
                const float trust = clamp((old_sin - 0.05f) / 0.15f, 0.0f, 1.0f);
                if (trust > 0.0f && new_hinge.LengthSquared() > 1.0e-6f)
                {
                    Vector3 from = swing * old_hinge.Normalized();
                    Vector3 to = new_hinge.Normalized();
                    from = from - new_upper * from.Dot(new_upper);
                    to = to - new_upper * to.Dot(new_upper);
                    // a hinge flipped past 90 degrees is a knee bending backwards in the clip, leave it
                    if (from.LengthSquared() > 1.0e-6f && to.LengthSquared() > 1.0e-6f && from.Normalized().Dot(to.Normalized()) > 0.0f)
                    {
                        twist = Quaternion::Lerp(Quaternion::Identity, Quaternion::FromRotation(from, to), trust);
                    }
                }
            }
            const Quaternion thigh_delta = twist * swing;
            const Quaternion root_rot = thigh_delta * globals[root_index].GetRotation();

            const int16_t root_parent = skeleton.parent_indices[root_index];
            const Matrix root_parent_global = root_parent < 0
                ? Matrix::Identity
                : globals[static_cast<uint32_t>(root_parent)];

            const Matrix root_global_ik = make_trs(
                root_pos,
                root_rot,
                globals[root_index].GetScale()
            );
            local_matrices[root_index] = to_local(root_global_ik, root_parent_global);

            // the calf rides the thigh first, then bends about the hinge alone, so it never twists
            // against the thigh
            const Vector3 old_lower = thigh_delta * (end_pos - mid_pos).Normalized();
            const Vector3 new_lower = (blended_end - blended_mid).Normalized();
            if (new_lower.LengthSquared() < k_epsilon)
            {
                return false;
            }

            const Quaternion mid_rot_global = Quaternion::FromRotation(old_lower, new_lower) * thigh_delta *
                globals[mid_index].GetRotation();
            const Matrix mid_global_ik = make_trs(
                blended_mid,
                mid_rot_global,
                globals[mid_index].GetScale()
            );
            local_matrices[mid_index] = to_local(mid_global_ik, root_global_ik);
            return true;
        }

        bool PlantFoot(
            const Skeleton& skeleton,
            vector<Matrix>& local_matrices,
            const uint32_t end_index,
            const Quaternion& clip_rotation_model,
            const Vector3& ground_normal_model,
            const float tilt_weight
        )
        {
            if (local_matrices.size() != skeleton.joint_count || end_index >= skeleton.joint_count)
            {
                return false;
            }

            const float w = clamp(tilt_weight, 0.0f, 1.0f);

            Vector3 w_up = ground_normal_model.LengthSquared() < k_epsilon ? Vector3::Up : ground_normal_model.Normalized();
            // keep sole facing above the surface
            if (w_up.Dot(Vector3::Up) < 0.0f)
            {
                w_up = -w_up;
            }

            vector<Matrix> globals(skeleton.joint_count);
            skeleton.ComputeGlobalPose(local_matrices, globals);

            // the slope is the only thing the clip does not know about, so the ground tilt is the
            // whole correction, flattening the sole onto the ground would erase heel strike and toe off
            Quaternion end_rot_blend = clip_rotation_model;
            if (w > 0.0f && w_up.Dot(Vector3::Up) < 0.99999f)
            {
                const Quaternion planted = Quaternion::FromRotation(Vector3::Up, w_up) * clip_rotation_model;
                end_rot_blend = Quaternion::Lerp(clip_rotation_model, planted, w);
            }

            const int16_t parent = skeleton.parent_indices[end_index];
            const Matrix parent_global = parent < 0
                ? Matrix::Identity
                : globals[static_cast<uint32_t>(parent)];

            local_matrices[end_index] = to_local(
                make_trs(
                    globals[end_index].GetTranslation(),
                    end_rot_blend,
                    globals[end_index].GetScale()
                ),
                parent_global
            );

            // toe locals are deliberately untouched, foot and toes are one rigid sole and the toes
            // must ride the plant delta, world locking them creases the sole at the ball

            return true;
        }
    }
}
