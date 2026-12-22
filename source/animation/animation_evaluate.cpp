/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "animation_evaluate.h"
#include "animation_clip.h"
#include "skeleton.h"
#include "skeletal_mesh_binding.h"
#include "../core/thread_pool.h"
#include <cmath>
#include <cstring>
//================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        // resolve a frame to the two samples that straddle it, shared by all three stream types
        struct SamplePair
        {
            uint32_t i0 = 0;
            uint32_t i1 = 0;
            float t     = 0.0f;
        };

        SamplePair resolve_samples(const AnimChannel& channel, const float frame)
        {
            SamplePair pair;
            const float clamped = clamp(
                frame,
                0.0f,
                static_cast<float>(channel.sample_count - 1)
            );
            pair.i0 = channel.first_sample + static_cast<uint32_t>(clamped);
            pair.i1 = channel.first_sample + min(
                static_cast<uint32_t>(clamped) + 1u,
                channel.sample_count - 1u
            );
            pair.t = clamped - floorf(clamped);
            return pair;
        }

        template <typename TStream>
        void build_stream_index(
            const TStream& stream,
            const uint32_t joint_count,
            vector<int32_t>& channel_index,
            vector<int32_t>& constant_index
        )
        {
            channel_index.assign(joint_count, -1);
            constant_index.assign(joint_count, -1);

            for (size_t i = 0; i < stream.constants.size(); ++i)
            {
                const uint32_t bone = stream.constants[i].bone_index;
                if (bone < joint_count)
                {
                    constant_index[bone] = static_cast<int32_t>(i);
                }
            }

            for (size_t i = 0; i < stream.channels.size(); ++i)
            {
                const AnimChannel& channel = stream.channels[i];
                if (channel.bone_index < joint_count && channel.sample_count > 0)
                {
                    channel_index[channel.bone_index] = static_cast<int32_t>(i);
                }
            }
        }

        bool is_finite_vector(const Vector3& v)
        {
            return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
        }

        // a rotation as axis times angle, this form decays like a plain vector
        Vector3 quaternion_to_rotation_vector(const Quaternion& q_in)
        {
            Quaternion q = q_in.Normalized();
            // shortest path, the offset must never take the long way round
            if (q.w < 0.0f)
            {
                q = -q;
            }

            const Vector3 axis(q.x, q.y, q.z);
            const float length = axis.Length();
            if (length < 1.0e-8f)
            {
                // small angle, sin(a/2) ~ a/2
                return axis * 2.0f;
            }

            const float angle = 2.0f * atan2f(length, q.w);
            return axis * (angle / length);
        }

        Quaternion rotation_vector_to_quaternion(const Vector3& v)
        {
            const float angle = v.Length();
            if (angle < 1.0e-8f)
            {
                return Quaternion::Identity;
            }

            return Quaternion::FromAxisAngle(v / angle, angle);
        }

        // critically damped decay with an exact closed form, never overshoots and needs no clamping
        void decay_spring(Vector3& x, Vector3& v, const float halflife, const float dt)
        {
            const float y = (4.0f * 0.69314718056f / (halflife + 1.0e-5f)) * 0.5f;
            const Vector3 j = v + x * y;
            const float e = expf(-y * dt);

            x = (x + j * dt) * e;
            v = (v - j * (y * dt)) * e;
        }

        // Skin matrices are transposed once per bone/section. Their rows can
        // then be loaded directly for all vertices influenced by that bone.
        Vector3 skin_position(const Matrix& rows, const Vector3& v)
        {
            __m128 result = _mm_fmadd_ps(rows.Column(0), _mm_broadcast_ss(&v.x), rows.Column(3));
            result = _mm_fmadd_ps(rows.Column(1), _mm_broadcast_ss(&v.y), result);
            result = _mm_fmadd_ps(rows.Column(2), _mm_broadcast_ss(&v.z), result);
            const __m128 w = simd::splat<3>(result);
            if (_mm_cvtss_f32(w) != 1.0f) result = _mm_div_ps(result, w);
            return Vector3(result);
        }

        Vector3 skin_direction(const Matrix& rows, const Vector3& v)
        {
            __m128 result = _mm_mul_ps(rows.Column(0), _mm_broadcast_ss(&v.x));
            result = _mm_fmadd_ps(rows.Column(1), _mm_broadcast_ss(&v.y), result);
            result = _mm_fmadd_ps(rows.Column(2), _mm_broadcast_ss(&v.z), result);
            return Vector3(result);
        }

        // vertex_pack::pack_oct_snorm16 for both directions in parallel.
        // Lanes are normal.xy and tangent.xy, including the lower hemisphere fold.
        void pack_skin_directions(RHI_Vertex_PosTexNorTan& vertex, __m128 normal, __m128 tangent)
        {
            const __m128 one = _mm_set1_ps(1.0f);
            const __m128 xy = _mm_movelh_ps(normal, tangent);
            const __m128 z = _mm_shuffle_ps(normal, tangent, _MM_SHUFFLE(2, 2, 2, 2));
            const auto swap_xy = [](__m128 v) { return _mm_permute_ps(v, _MM_SHUFFLE(2, 3, 0, 1)); };
            const __m128 abs_xy = simd::abs(xy);
            const __m128 length = _mm_add_ps(_mm_add_ps(abs_xy, swap_xy(abs_xy)), simd::abs(z));
            const __m128 inv = _mm_div_ps(one, _mm_max_ps(_mm_set1_ps(1.0e-20f), length));
            const __m128 projected = _mm_mul_ps(xy, inv);
            const __m128 sign = _mm_and_ps(_mm_cmplt_ps(projected, _mm_setzero_ps()), simd::sign_mask());
            const __m128 folded = _mm_xor_ps(sign, _mm_sub_ps(one, swap_xy(simd::abs(projected))));
            const __m128 oct = _mm_blendv_ps(projected, folded, _mm_cmplt_ps(z, _mm_setzero_ps()));
            const __m128 scaled = _mm_mul_ps(_mm_min_ps(one, _mm_max_ps(_mm_set1_ps(-1.0f), oct)), _mm_set1_ps(32767.0f));

            // The integer part is exactly representable. Testing the remainder
            // rounds ties away from zero without rounding a float half-step up.
            const __m128i whole = _mm_cvttps_epi32(scaled);
            const __m128 fraction = _mm_sub_ps(scaled, _mm_cvtepi32_ps(whole));
            const __m128i up = _mm_castps_si128(_mm_cmpge_ps(fraction, _mm_set1_ps(0.5f)));
            const __m128i down = _mm_castps_si128(_mm_cmple_ps(fraction, _mm_set1_ps(-0.5f)));
            const __m128i quantized = _mm_sub_epi32(_mm_add_epi32(whole, down), up);
            const __m128i packed = _mm_packs_epi32(quantized, quantized);
            vertex.nor = static_cast<uint32_t>(_mm_cvtsi128_si32(packed));
            vertex.tan = static_cast<uint32_t>(_mm_extract_epi32(packed, 1));
        }

        // Imported weights can have empty slots before the one effective joint.
        uint32_t single_bone(const SkeletalVertexInfluence& influence)
        {
            uint32_t bone = UINT32_MAX;
            for (uint32_t i = 0; i < 4; ++i)
            {
                if (influence.bone_weights[i] == 0.0f) continue;
                if (influence.bone_weights[i] != 1.0f || bone != UINT32_MAX) return UINT32_MAX;
                bone = influence.bone_indices[i];
            }
            return bone;
        }

        // Zero selects the original checked path for sparse or malformed weights.
        uint8_t packed_influence_count(const SkeletalVertexInfluence& influence, size_t bone_limit)
        {
            uint8_t count = 0;
            for (uint32_t w = 0; w < 4; ++w)
            {
                const float weight = influence.bone_weights[w];
                if (weight == 0.0f) continue;
                if (w != count || !(weight > 0.0f) || !isfinite(weight) || influence.bone_indices[w] >= bone_limit)
                    return 0;
                ++count;
            }
            return count;
        }
    }

    namespace animation_evaluate
    {
        void EnsureSampleIndex(const AnimationClip& clip)
        {
            ClipSampleIndex& index = clip.sample_index;
            if (index.built || clip.joint_count == 0)
            {
                return;
            }

            const uint32_t joint_count = clip.joint_count;
            build_stream_index(
                clip.position_stream, joint_count, index.position_channel, index.position_constant);
            build_stream_index(
                clip.rotation_stream, joint_count, index.rotation_channel, index.rotation_constant);
            build_stream_index(
                clip.scale_stream, joint_count, index.scale_channel, index.scale_constant);

            index.built = true;
        }

        bool SampleLocals(
            const AnimationClip& clip,
            const Skeleton& skeleton,
            float time_seconds,
            vector<Matrix>& out_local_matrices,
            const bool loop
        )
        {
            const uint32_t joint_count = skeleton.joint_count;
            if (joint_count == 0 || skeleton.bind_local_matrices.size() != joint_count)
            {
                return false;
            }

            float time = time_seconds;
            if (clip.duration_seconds > 0.0f)
            {
                if (loop)
                {
                    time = fmodf(time, clip.duration_seconds);
                    if (time < 0.0f)
                    {
                        time += clip.duration_seconds;
                    }
                }
                else
                {
                    time = clamp(time, 0.0f, clip.duration_seconds);
                }
            }
            else
            {
                time = 0.0f;
            }

            const float frame = time * clip.sample_rate;

            // assigning into a caller owned buffer reuses its capacity, no allocation per frame
            out_local_matrices = skeleton.bind_local_matrices;

            EnsureSampleIndex(clip);
            const ClipSampleIndex& index = clip.sample_index;
            if (!index.built)
            {
                return true;
            }

            // walk only the bones the clip actually animates, the rest keep their bind local
            const bool have_sampled_list = !clip.sampled_bones.empty();
            const size_t bone_total = have_sampled_list ? clip.sampled_bones.size() : joint_count;

            // the table is sized by the clip, the pose by the skeleton, a bone must be valid in both
            const uint32_t bone_limit = min(joint_count, static_cast<uint32_t>(index.position_channel.size()));

            for (size_t n = 0; n < bone_total; ++n)
            {
                const uint32_t i = have_sampled_list
                    ? clip.sampled_bones[n]
                    : static_cast<uint32_t>(n);
                if (i >= bone_limit)
                {
                    continue;
                }

                const Matrix& bind_local = skeleton.bind_local_matrices[i];
                Vector3 pos = bind_local.GetTranslation();
                Quaternion rot = bind_local.GetRotation();
                Vector3 scale = bind_local.GetScale();
                if (fabsf(scale.x) < 1.0e-6f || fabsf(scale.y) < 1.0e-6f || fabsf(scale.z) < 1.0e-6f)
                {
                    scale = Vector3::One;
                }

                bool animated = false;

                if (const int32_t c = index.position_constant[i]; c >= 0)
                {
                    pos = clip.position_stream.constants[c].value;
                    animated = true;
                }
                else if (const int32_t c = index.position_channel[i]; c >= 0)
                {
                    const AnimChannel& channel = clip.position_stream.channels[c];
                    if (channel.sample_count == 1)
                    {
                        pos = clip.position_stream.values[channel.first_sample];
                    }
                    else
                    {
                        const SamplePair s = resolve_samples(channel, frame);
                        pos = Vector3::Lerp(
                            clip.position_stream.values[s.i0],
                            clip.position_stream.values[s.i1],
                            s.t
                        );
                    }
                    animated = true;
                }

                if (const int32_t c = index.rotation_constant[i]; c >= 0)
                {
                    rot = clip.rotation_stream.constants[c].value;
                    animated = true;
                }
                else if (const int32_t c = index.rotation_channel[i]; c >= 0)
                {
                    const AnimChannel& channel = clip.rotation_stream.channels[c];
                    if (channel.sample_count == 1)
                    {
                        rot = clip.rotation_stream.values[channel.first_sample];
                    }
                    else
                    {
                        const SamplePair s = resolve_samples(channel, frame);
                        rot = Quaternion::Lerp(
                            clip.rotation_stream.values[s.i0],
                            clip.rotation_stream.values[s.i1],
                            s.t
                        );
                    }
                    animated = true;
                }

                if (const int32_t c = index.scale_constant[i]; c >= 0)
                {
                    scale = clip.scale_stream.constants[c].value;
                    animated = true;
                }
                else if (const int32_t c = index.scale_channel[i]; c >= 0)
                {
                    const AnimChannel& channel = clip.scale_stream.channels[c];
                    if (channel.sample_count == 1)
                    {
                        scale = clip.scale_stream.values[channel.first_sample];
                    }
                    else
                    {
                        const SamplePair s = resolve_samples(channel, frame);
                        scale = Vector3::Lerp(
                            clip.scale_stream.values[s.i0],
                            clip.scale_stream.values[s.i1],
                            s.t
                        );
                    }
                    animated = true;
                }

                if (!animated || !is_finite_vector(pos) || !is_finite_vector(scale))
                {
                    continue;
                }

                out_local_matrices[i] = Matrix(pos, rot, scale);
            }

            return true;
        }

        void PoseInertializer::Reset()
        {
            m_offsets.clear();
            m_active = false;
        }

        void PoseInertializer::Transition(
            const vector<Matrix>& src,
            const vector<Matrix>& src_previous,
            const vector<Matrix>& dst,
            const vector<Matrix>& dst_next,
            const float delta_time
        )
        {
            if (src.empty() || src.size() != dst.size())
            {
                Reset();
                return;
            }

            const float dt = delta_time > 1.0e-5f ? delta_time : 0.016f;
            const float inv_dt = 1.0f / dt;
            const bool has_src_velocity = src_previous.size() == src.size();
            const bool has_dst_velocity = dst_next.size() == dst.size();

            m_offsets.resize(src.size());

            for (size_t i = 0; i < src.size(); ++i)
            {
                JointOffset& offset = m_offsets[i];

                const Vector3 src_p = src[i].GetTranslation();
                const Vector3 dst_p = dst[i].GetTranslation();
                offset.position = src_p - dst_p;

                Vector3 src_velocity = Vector3::Zero;
                if (has_src_velocity)
                {
                    src_velocity = (src_p - src_previous[i].GetTranslation()) * inv_dt;
                }

                Vector3 dst_velocity = Vector3::Zero;
                if (has_dst_velocity)
                {
                    dst_velocity = (dst_next[i].GetTranslation() - dst_p) * inv_dt;
                }

                offset.position_velocity = src_velocity - dst_velocity;

                const Quaternion src_r = src[i].GetRotation();
                const Quaternion dst_r = dst[i].GetRotation();
                offset.rotation = quaternion_to_rotation_vector(src_r * dst_r.Inverse());

                Vector3 src_angular = Vector3::Zero;
                if (has_src_velocity)
                {
                    src_angular = quaternion_to_rotation_vector(
                        src_r * src_previous[i].GetRotation().Inverse()) * inv_dt;
                }

                Vector3 dst_angular = Vector3::Zero;
                if (has_dst_velocity)
                {
                    dst_angular = quaternion_to_rotation_vector(
                        dst_next[i].GetRotation() * dst_r.Inverse()) * inv_dt;
                }

                offset.rotation_velocity = src_angular - dst_angular;
            }

            m_active = true;
        }

        void PoseInertializer::Apply(
            vector<Matrix>& pose,
            const float delta_time,
            const float halflife
        )
        {
            if (!m_active || m_offsets.size() != pose.size())
            {
                return;
            }

            const float dt = delta_time > 0.0f ? delta_time : 0.016f;
            bool any_remaining = false;

            for (size_t i = 0; i < pose.size(); ++i)
            {
                JointOffset& offset = m_offsets[i];

                decay_spring(offset.position, offset.position_velocity, halflife, dt);
                decay_spring(offset.rotation, offset.rotation_velocity, halflife, dt);

                if (!is_finite_vector(offset.position) || !is_finite_vector(offset.rotation))
                {
                    offset = {};
                    continue;
                }

                const bool position_done =
                    offset.position.LengthSquared() < 1.0e-10f &&
                    offset.position_velocity.LengthSquared() < 1.0e-10f;
                const bool rotation_done =
                    offset.rotation.LengthSquared() < 1.0e-10f &&
                    offset.rotation_velocity.LengthSquared() < 1.0e-10f;

                if (position_done && rotation_done)
                {
                    offset = {};
                    continue;
                }

                any_remaining = true;

                pose[i] = Matrix(
                    pose[i].GetTranslation() + offset.position,
                    rotation_vector_to_quaternion(offset.rotation) * pose[i].GetRotation(),
                    pose[i].GetScale()
                );
            }

            m_active = any_remaining;
        }

        bool SkinMesh(
            const SkeletalMeshBinding& binding,
            const vector<Matrix>& global_matrices,
            const vector<Matrix>& bind_inverse_global_matrices,
            const vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
            vector<RHI_Vertex_PosTexNorTan>& out_vertices,
            vector<Matrix>& skin_matrices,
            const vector<uint8_t>* active_sections,
            vector<SkinBindSection>* bind_cache
        )
        {
            if (bind_vertices.empty() || global_matrices.empty())
            {
                return false;
            }

            if (out_vertices.size() != bind_vertices.size())
            {
                out_vertices = bind_vertices;
            }

            // A character can have many small clothing and body sections. Share a
            // single parallel loop across disjoint sections with independent palettes.
            struct SectionJob
            {
                const SkeletalMeshSection* section;
                SkinBindVertex* decoded;
                uint8_t* influence_counts;
                size_t matrix_offset;
                size_t bone_limit;
                bool affine;
                bool decode;
            };
            SectionJob jobs[16];
            size_t count = 0;
            uint32_t total = 0;
            const size_t bones = global_matrices.size();

            auto skin_vertices = [&](const SectionJob& job, uint32_t vertex_start, uint32_t vertex_end)
            {
                const SkeletalMeshSection& section = *job.section;
                const Matrix* matrices = skin_matrices.data() + job.matrix_offset;
                const size_t bone_limit = job.bone_limit;
                const bool affine = job.affine;
                SkinBindVertex temporary;
                for (
                    uint32_t local_v = vertex_start;
                    local_v < vertex_end;
                    local_v++
                )
                {
                    const uint32_t vertex_index =
                        section.vertex_input_offset +
                        local_v;
                    const SkeletalVertexInfluence& influence =
                        section.influences[local_v];
                    SkinBindVertex& bind = job.decoded ? job.decoded[local_v] : temporary;
                    if (!job.decoded || job.decode)
                    {
                        const auto& vertex = bind_vertices[vertex_index];
                        bind = { vertex.get_position(), vertex.get_normal(), vertex.get_tangent() };
                        if (job.influence_counts)
                            job.influence_counts[local_v] = packed_influence_count(influence, bone_limit);
                    }
                    const Vector3& bind_pos = bind.position;
                    const Vector3& bind_nor = bind.normal;
                    const Vector3& bind_tan = bind.tangent;

                    auto& vertex = out_vertices[vertex_index];
                    if (affine)
                    {
                        // Each half of a palette load is one transposed matrix column.
                        // Blend in bone order and keep directions in registers through packing.
                        __m256 c01 = _mm256_setzero_ps(), c23 = c01;
                        float weight_sum = 0.0f;
                        const uint8_t prefix = job.influence_counts ? job.influence_counts[local_v] : 0;
                        const auto blend = [&](uint32_t w)
                        {
                            const Matrix& skin = matrices[influence.bone_indices[w]];
                            const float weight = influence.bone_weights[w];
                            const __m256 factor = _mm256_set1_ps(weight);
                            c01 = _mm256_fmadd_ps(_mm256_loadu_ps(&skin.m00), factor, c01);
                            c23 = _mm256_fmadd_ps(_mm256_loadu_ps(&skin.m02), factor, c23);
                            weight_sum += weight;
                        };
                        if (prefix >= 2)
                        {
                            blend(0);
                            blend(1);
                            if (prefix >= 3) blend(2);
                            if (prefix == 4) blend(3);
                        }
                        else if (prefix == 1 ||
                            (influence.bone_weights[0] > 0.0f && influence.bone_weights[1] <= 0.0f &&
                             influence.bone_weights[2] <= 0.0f && influence.bone_weights[3] <= 0.0f))
                        {
                            const uint16_t index = influence.bone_indices[0];
                            if (index < bone_limit)
                            {
                                const Matrix& skin = matrices[index];
                                c01 = _mm256_loadu_ps(&skin.m00);
                                c23 = _mm256_loadu_ps(&skin.m02);
                                weight_sum = 1.0f; // rigid vertices use the bone directly
                            }
                        }
                        else
                        {
                            for (uint32_t w = 0; w < 4; ++w)
                            {
                                if (influence.bone_weights[w] <= 0.0f || influence.bone_indices[w] >= bone_limit) continue;
                                blend(w);
                            }
                        }

                        const __m128 c0 = _mm256_castps256_ps128(c01);
                        const __m128 c1 = _mm256_extractf128_ps(c01, 1);
                        const __m128 c2 = _mm256_castps256_ps128(c23);
                        const __m128 c3 = _mm256_extractf128_ps(c23, 1);
                        const auto transform = [&](const Vector3& v, __m128 translation)
                        {
                            __m128 r = _mm_fmadd_ps(c0, _mm_set1_ps(v.x), translation);
                            r = _mm_fmadd_ps(c1, _mm_set1_ps(v.y), r);
                            return _mm_fmadd_ps(c2, _mm_set1_ps(v.z), r);
                        };
                        __m128 position = transform(bind_pos, c3);
                        const float length_sq = simd::dot3(position, position);
                        if (weight_sum <= 0.0f || !isfinite(length_sq) || length_sq > 1.0e12f)
                        {
                            vertex.set_position(bind_pos);
                            vertex.set_normal(bind_nor);
                            vertex.set_tangent(bind_tan);
                            continue;
                        }
                        if (fabsf(weight_sum - 1.0f) > 1.0e-4f)
                            position = _mm_div_ps(position, _mm_set1_ps(weight_sum));

                        const __m128 normal = transform(bind_nor, _mm_setzero_ps());
                        const __m128 tangent = transform(bind_tan, _mm_setzero_ps());
                        simd::store3(vertex.pos, position);
                        pack_skin_directions(vertex,
                            simd::dot3(normal, normal) > 1.0e-12f ? normal : bind_nor.Simd(),
                            simd::dot3(tangent, tangent) > 1.0e-12f ? tangent : bind_tan.Simd());
                        continue;
                    }

                    // For projective matrices the homogeneous divide precedes weighting.
                    Vector3 skinned = Vector3::Zero;
                    Vector3 skinned_nor = Vector3::Zero;
                    Vector3 skinned_tan = Vector3::Zero;
                    float weight_sum = 0.0f;
                    for (uint32_t w = 0; w < 4; ++w)
                    {
                        const float weight = influence.bone_weights[w];
                        const uint16_t index = influence.bone_indices[w];
                        if (weight <= 0.0f || index >= bone_limit) continue;
                        const Matrix& skin = matrices[index];
                        skinned += skin_position(skin, bind_pos) * weight;
                        skinned_nor += skin_direction(skin, bind_nor) * weight;
                        skinned_tan += skin_direction(skin, bind_tan) * weight;
                        weight_sum += weight;
                    }

                    if (weight_sum <= 0.0f || !is_finite_vector(skinned) || skinned.LengthSquared() > 1.0e12f)
                    {
                        vertex.set_position(bind_pos);
                        vertex.set_normal(bind_nor);
                        vertex.set_tangent(bind_tan);
                        continue;
                    }
                    if (fabsf(weight_sum - 1.0f) > 1.0e-4f)
                        skinned = skinned / weight_sum;
                    vertex.set_position(skinned);
                    pack_skin_directions(vertex,
                        (skinned_nor.LengthSquared() > 1.0e-12f ? skinned_nor : bind_nor).Simd(),
                        (skinned_tan.LengthSquared() > 1.0e-12f ? skinned_tan : bind_tan).Simd());
                }
            };

            auto flush = [&]()
            {
                if (!total)
                    return;

                auto run = [&](uint32_t first, uint32_t last)
                {
                    uint32_t offset = 0;
                    for (size_t i = 0; i < count && offset < last; ++i)
                    {
                        const SectionJob& job = jobs[i];
                        const uint32_t end = offset + job.section->vertex_count;
                        if (first < end)
                        {
                            skin_vertices(job, max(first, offset) - offset, min(last, end) - offset);
                        }
                        offset = end;
                    }
                };
                if (total >= 1024)
                    ThreadPool::ParallelLoop(move(run), total);
                else
                    run(0, total);
                count = 0;
                total = 0;
            };

            uint32_t batch_end = 0;
            const auto& sections = binding.GetSections();
            if (bind_cache)
                bind_cache->resize(sections.size());
            for (size_t section_index = 0; section_index < sections.size(); ++section_index)
            {
                if (active_sections && section_index < active_sections->size() && !(*active_sections)[section_index])
                {
                    continue;
                }

                const SkeletalMeshSection& section = sections[section_index];
                if (!section.IsValid() || section.vertex_count == 0)
                {
                    continue;
                }

                const uint32_t end = section.vertex_input_offset + section.vertex_count;
                if (end < section.vertex_input_offset || end > bind_vertices.size())
                {
                    continue;
                }

                // Imported sections may follow material order. Only overlapping
                // writes require a barrier. The search is bounded by the batch size.
                if (count == size(jobs) || (section.vertex_input_offset < batch_end &&
                    any_of(jobs, jobs + count, [&](const SectionJob& prior)
                    {
                        const uint32_t first = prior.section->vertex_input_offset;
                        return first < end && section.vertex_input_offset < first + prior.section->vertex_count;
                    })))
                {
                    flush();
                    batch_end = 0;
                }
                batch_end = max(batch_end, end);

                SectionJob& job = jobs[count];
                job = {};
                job.section = &section;
                const bool use_assimp_offset = section.inverse_bind_matrices.size() >= bones;
                job.bone_limit = use_assimp_offset ? bones : min(bones, bind_inverse_global_matrices.size());
                if (bind_cache)
                {
                    SkinBindSection& cached = (*bind_cache)[section_index];
                    job.decode = cached.vertex_input_offset != section.vertex_input_offset || cached.vertices.size() != section.vertex_count ||
                        cached.influences != section.influences.data() || cached.bone_limit != job.bone_limit;
                    if (job.decode)
                    {
                        cached.vertex_input_offset = section.vertex_input_offset;
                        cached.vertices.resize(section.vertex_count);
                        cached.influence_counts.resize(section.vertex_count);
                        cached.influences = section.influences.data();
                        cached.bone_limit = job.bone_limit;

                        const uint32_t bone = single_bone(section.influences.front());
                        const bool rigid = bone < job.bone_limit && all_of(section.influences.begin(), section.influences.end(),
                            [&](const SkeletalVertexInfluence& v) { return single_bone(v) == bone; });
                        cached.rigid_bone = rigid ? bone : UINT32_MAX;
                    }
                    job.decoded = cached.vertices.data();
                    job.influence_counts = cached.influence_counts.data();
                }

                // Consecutive sections often share a skeleton and identical offsets.
                // Only reuse the current pose's palette when the multiplication order
                // and all inverse bind matrices match exactly.
                const SectionJob* previous = count ? &jobs[count - 1] : nullptr;
                if (previous && (previous->section->inverse_bind_matrices.size() >= bones) == use_assimp_offset &&
                    (!use_assimp_offset || memcmp(previous->section->inverse_bind_matrices.data(),
                        section.inverse_bind_matrices.data(), bones * sizeof(Matrix)) == 0))
                {
                    job.matrix_offset = previous->matrix_offset;
                    job.affine = previous->affine;
                }
                else
                {
                    job.matrix_offset = previous ? previous->matrix_offset + bones : 0;
                    if (skin_matrices.size() < job.matrix_offset + bones)
                        skin_matrices.resize(job.matrix_offset + bones);
                    job.affine = true;
                    for (size_t i = 0; i < job.bone_limit; ++i)
                    {
                        Matrix& skin = skin_matrices[job.matrix_offset + i];
                        // Assimp column skin is G * offset * v. Our row-vector form is offset * global.
                        skin = use_assimp_offset ? section.inverse_bind_matrices[i] * global_matrices[i]
                                                 : global_matrices[i] * bind_inverse_global_matrices[i];
                        skin.Transpose();
                        job.affine = job.affine && skin.m30 == 0.0f && skin.m31 == 0.0f && skin.m32 == 0.0f && skin.m33 == 1.0f;
                    }
                }
                // Keep the exact palette entry used for this upload, including section-specific offsets.
                if (bind_cache)
                {
                    SkinBindSection& cached = (*bind_cache)[section_index];
                    if (cached.rigid_bone != UINT32_MAX)
                        cached.rigid_pose = skin_matrices[job.matrix_offset + cached.rigid_bone].Transposed();
                }
                ++count;
                total += section.vertex_count;
            }
            flush();

            return true;
        }
    }
}
