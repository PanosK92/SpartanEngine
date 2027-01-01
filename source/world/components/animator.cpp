/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "../../profiling/world_work.h"
#include "../../profiling/profiler.h"
#include <cctype>
#include <unordered_map>
#include "animator.h"
#include "camera.h"
#include "render.h"
#include "../entity.h"
#include "../environment/environment.h"
#include "../environment/ocean_wake.h"
#include "../world.h"
#include "../../animation/animation_clip.h"
#include "../../animation/animation_evaluate.h"
#include "../../animation/animation_ik.h"
#include "../../animation/skeleton.h"
#include "../../animation/skeletal_mesh_binding.h"
#include "../../animation/steering_grip.h"
#include "../../core/engine.h"
#include "../../core/progress_tracker.h"
#include "../../core/timer.h"
#include "../../core/thread_pool.h"
#include "../../geometry/mesh.h"
#include "../../physics/physics_world.h"
#include "../../rendering/renderer.h"
#include "../../rendering/resources/geometry_buffer.h"
#include "../../rhi/device.h"
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        struct SkinningJob
        {
            Animator* animator;
            shared_ptr<Mesh> mesh;
            bool succeeded = false;
        };
        bool batch_skinning = false;
        vector<SkinningJob> skinning_jobs;
        uint32_t skinning_frame = 0;

        // every authoring tool names leg joints differently: thigh_l, thigh.L, UpperLeg.L,
        // LeftUpLeg, mixamorig:LeftUpLeg. strip the namespace, case, separators and trailing
        // numbering so one matcher covers all of them
        string normalize_joint_name(const string& name)
        {
            size_t start = name.rfind(':');
            start = (start == string::npos) ? 0 : start + 1;

            string out;
            out.reserve(name.size());
            for (size_t i = start; i < name.size(); ++i)
            {
                const unsigned char c = static_cast<unsigned char>(name[i]);
                if (c == '_' || c == '.' || c == '-' || c == ' ')
                {
                    continue;
                }
                out.push_back(static_cast<char>(::tolower(c)));
            }

            // thigh_l_01 and thigh_l are the same joint
            while (!out.empty() && out.back() >= '0' && out.back() <= '9')
            {
                out.pop_back();
            }

            return out;
        }

        // -1 unknown, 0 right, 1 left. runs on the raw name because an isolated side token, as in
        // the biped style "Bip01 L Thigh", becomes invisible once separators are stripped
        int32_t joint_side_from_tokens(const string& name)
        {
            string token;
            token.reserve(name.size());

            for (size_t i = 0; i <= name.size(); ++i)
            {
                const bool at_end = i == name.size();
                const unsigned char c = at_end ? 0 : static_cast<unsigned char>(name[i]);
                if (!at_end && c != '_' && c != '.' && c != '-' && c != ':' && c != ' ')
                {
                    token.push_back(static_cast<char>(::tolower(c)));
                    continue;
                }

                if (token == "l" || token == "left")
                {
                    return 1;
                }
                if (token == "r" || token == "right")
                {
                    return 0;
                }
                token.clear();
            }

            return -1;
        }

        // true when the joint belongs to the requested side
        bool joint_matches_side(
            const string& raw,
            const string& normalized,
            const bool want_left
        )
        {
            if (const int32_t side = joint_side_from_tokens(raw); side >= 0)
            {
                return want_left == (side == 1);
            }

            if (normalized.find("left") != string::npos)
            {
                return want_left;
            }
            if (normalized.find("right") != string::npos)
            {
                return !want_left;
            }
            if (normalized.empty())
            {
                return false;
            }

            // glued side tag, thighl or lthigh
            const char tag = normalized.back() == 'l' || normalized.back() == 'r'
                ? normalized.back()
                : normalized.front();
            if (tag != 'l' && tag != 'r')
            {
                return false;
            }

            return want_left ? tag == 'l' : tag == 'r';
        }

        // first keyword that hits wins, so order the list most specific first
        int32_t find_joint_by_role(
            const Skeleton& skeleton,
            const vector<const char*>& include,
            const vector<const char*>& exclude,
            const bool want_left
        )
        {
            if (skeleton.joint_names.size() != skeleton.joint_count)
            {
                return -1;
            }

            vector<string> normalized(skeleton.joint_count);
            for (uint32_t i = 0; i < skeleton.joint_count; ++i)
            {
                normalized[i] = normalize_joint_name(skeleton.joint_names[i]);
            }

            for (const char* keyword : include)
            {
                for (uint32_t i = 0; i < skeleton.joint_count; ++i)
                {
                    const string& candidate = normalized[i];
                    if (candidate.find(keyword) == string::npos)
                    {
                        continue;
                    }

                    bool rejected = false;
                    for (const char* banned : exclude)
                    {
                        if (candidate.find(banned) != string::npos)
                        {
                            rejected = true;
                            break;
                        }
                    }
                    if (rejected ||
                        !joint_matches_side(skeleton.joint_names[i], candidate, want_left))
                    {
                        continue;
                    }

                    return static_cast<int32_t>(i);
                }
            }

            return -1;
        }
    }

    Animator::Animator(Entity* entity) : Component(entity)
    {
    }

    void Animator::Initialize()
    {
        CaptureBindPose();
    }

    Animator::~Animator()
    {
        skinning_jobs.erase(remove_if(skinning_jobs.begin(), skinning_jobs.end(),
            [this](const SkinningJob& job) { return job.animator == this; }), skinning_jobs.end());
    }

    void Animator::BeginSkinningBatch()
    {
        batch_skinning = true;
        ++skinning_frame;
    }

    void Animator::FlushSkinningBatch()
    {
        batch_skinning = false;
        if (skinning_jobs.empty()) return;
        SP_PROFILE_CPU_START("animation_skin_batch");
        // Character meshes have very different vertex counts. Feed expensive jobs
        // first and let workers claim the next mesh instead of fixing equal job counts.
        static vector<uint32_t> order;
        order.resize(skinning_jobs.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        sort(order.begin(), order.end(), [](uint32_t a, uint32_t b)
        {
            return skinning_jobs[a].animator->m_bind_vertices.size() > skinning_jobs[b].animator->m_bind_vertices.size();
        });
        auto skin_job = [&](uint32_t i, bool profile_phases)
        {
            SkinningJob& job = skinning_jobs[order[i]];
            Animator* animator = job.animator;
            const auto& skeleton = job.mesh->GetSkeleton();
            const auto* binding = job.mesh->GetSkeletalMeshBinding();
            if (skeleton && binding)
            {
                if (profile_phases) SP_PROFILE_CPU_START("animation_skin_mesh");
                animator->RestoreSkippedSections(job.mesh.get(), *binding);
                const auto& active = animator->m_active_sections;
                auto skin = [&](const vector<uint8_t>& mask)
                {
                    return animation_evaluate::SkinMesh(*binding, animator->m_global_matrices,
                        skeleton->bind_inverse_global_matrices, animator->m_bind_vertices,
                        animator->m_skinned_vertices, animator->m_skin_matrices,
                        mask.empty() ? nullptr : &mask, &animator->m_skin_bind_cache);
                };

                // A garment uses its full submesh range, which may span multiple skin sections.
                // Require disjoint section writes even if the importer lists them in material order.
                vector<uint8_t> garments, body;
                auto split_for_cloth = [&]()
                {
                    constexpr uint32_t min_body_vertices = 32768; // amortize the extra worker dispatch
                    const auto& sections = binding->GetSections();
                    const auto& cloth = animator->m_cloth_state;
                    if (order.size() != 1 || ThreadPool::GetThreadCount() < 4 || !animator->m_cloth_enabled ||
                        cloth.built_mesh != job.mesh.get() || cloth.surfaces.empty() || active.size() != sections.size() ||
                        animator->m_bind_vertices.size() < min_body_vertices)
                        return false;

                    garments.resize(active.size());
                    body.resize(active.size());
                    uint64_t max_end = 0, body_vertices = 0, garment_vertices = 0;
                    for (size_t s = 0; s < active.size(); ++s)
                    {
                        const auto& section = sections[s];
                        if (!active[s] || !section.vertex_count) continue;
                        const uint64_t first = section.vertex_input_offset;
                        const uint64_t end = first + section.vertex_count;
                        if (!section.IsValid() || end > animator->m_bind_vertices.size()) return false;
                        if (first < max_end)
                        {
                            // Avoid quadratic checks on large, unordered imports.
                            if (active.size() > 64) return false;
                            for (size_t i = 0; i < s; ++i)
                            {
                                if (!active[i] || !sections[i].vertex_count) continue;
                                const uint64_t other = sections[i].vertex_input_offset;
                                if (other < end && first < other + sections[i].vertex_count) return false;
                            }
                        }
                        max_end = max(max_end, end);
                        const bool garment = any_of(cloth.surfaces.begin(), cloth.surfaces.end(), [&](const ClothSurface& surface)
                        {
                            return surface.vertex_offset < end && first < static_cast<uint64_t>(surface.vertex_offset) + surface.vertex_count;
                        });
                        (garment ? garments : body)[s] = 1;
                        (garment ? garment_vertices : body_vertices) += section.vertex_count;
                    }
                    return garment_vertices && body_vertices >= min_body_vertices;
                };

                const bool overlap = split_for_cloth();
                job.succeeded = skin(overlap ? garments : active);
                if (job.succeeded)
                {
                    auto simulate_cloth = [animator, mesh = job.mesh.get(), rig = skeleton.get()]()
                    {
                        animator->StepSkinnedCloth(mesh, *rig, animator->m_cloth_dt);
                    };
                    future<void> cloth_task;
                    if (overlap)
                    {
                        // The first pass sized the entire output. Only the body pass touches
                        // palette/cache storage, and its vertex writes are disjoint from cloth.
                        cloth_task = ThreadPool::AddTask(simulate_cloth);
                        try { job.succeeded = skin(body); }
                        catch (...) { cloth_task.wait(); throw; }
                    }
                    if (profile_phases)
                    {
                        SP_PROFILE_CPU_END();
                        SP_PROFILE_CPU_START("animation_cloth");
                    }
                    if (cloth_task.valid()) cloth_task.get();
                    else simulate_cloth();
                    if (job.succeeded)
                        animator->StepProceduralEyes(job.mesh.get(), *skeleton, animator->m_cloth_dt);
                }
                if (profile_phases) SP_PROFILE_CPU_END();
            }
        };
        // A nested ParallelLoop runs inline. With only a few characters due,
        // let their vertex loops use the pool instead of serializing each mesh.
        if (order.size() <= ThreadPool::GetThreadCount() / 2)
        {
            for (uint32_t i = 0; i < order.size(); ++i) skin_job(i, order.size() == 1);
        }
        else
        {
            atomic<uint32_t> next_job = 0;
            ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
            {
                for (uint32_t i = next_job.fetch_add(1, memory_order_relaxed); i < order.size();
                    i = next_job.fetch_add(1, memory_order_relaxed)) skin_job(i, false);
            }, static_cast<uint32_t>(order.size()));
        }
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("animation_publish_batch");
        for (SkinningJob& job : skinning_jobs)
        {
            CountWorldWork(WorldWork::animation_jobs);
            if (job.succeeded) CountWorldWork(WorldWork::animation_vertices, job.animator->m_skinned_vertices.size());
            if (!job.succeeded) continue;
            Animator* animator = job.animator;
            animator->m_skin_published = true;
            animator->PublishSkinnedVertices(job.mesh.get());
        }
        skinning_jobs.clear();
        SP_PROFILE_CPU_END();
    }

    void Animator::RestoreSkippedSections(Mesh* mesh, const SkeletalMeshBinding& binding)
    {
        // Swapping leaves the previous pose in scratch. Copy a section just once
        // when it stops updating, so both buffers agree while it stays inactive.
        if (m_last_skinned_sections.empty()) return;
        const auto& sections = binding.GetSections();
        if (m_last_skinned_mesh == mesh && m_active_sections.size() == sections.size() &&
            m_active_sections == m_last_skinned_sections) return;
        const auto& published = mesh->GetVertices();
        if (m_last_skinned_mesh != mesh || m_last_skinned_sections.size() != sections.size() ||
            m_active_sections.size() != sections.size() || m_skinned_vertices.size() != published.size())
        {
            m_skinned_vertices = published;
            return;
        }
        for (size_t s = 0; s < sections.size(); ++s)
        {
            const auto& section = sections[s];
            if (!m_last_skinned_sections[s] || (m_active_sections[s] && section.IsValid())) continue;
            const size_t first = section.vertex_input_offset;
            if (!section.vertex_count || first + section.vertex_count > published.size()) continue;
            copy_n(published.data() + first, section.vertex_count, m_skinned_vertices.data() + first);
        }
    }

    void Animator::PublishSkinnedVertices(Mesh* mesh)
    {
        auto& vertices = mesh->GetVertices();
        vertices.swap(m_skinned_vertices);
        const uint32_t base_offset = mesh->GetGlobalVertexOffset();
        const auto* binding = mesh->GetSkeletalMeshBinding();
        m_last_skinned_mesh = mesh;
        if (binding && !binding->GetSections().empty() && m_active_sections.size() == binding->GetSections().size())
        {
            const auto& sections = binding->GetSections();
            m_last_skinned_sections = m_active_sections;
            array<GeometryBuffer::VertexUpdate, 64> updates;
            size_t count = 0;
            for (size_t s = 0; s < sections.size(); ++s)
            {
                if (!m_active_sections[s]) continue;
                const auto& section = sections[s];
                const size_t first = section.vertex_input_offset;
                if (!section.vertex_count || first + section.vertex_count > vertices.size()) continue;
                updates[count++] = {vertices.data() + first, base_offset + section.vertex_input_offset, section.vertex_count};
                if (count == updates.size())
                {
                    GeometryBuffer::UpdateVertexRanges(updates);
                    count = 0;
                }
            }
            if (count) GeometryBuffer::UpdateVertexRanges({updates.data(), count});
        }
        else
        {
            m_last_skinned_sections.assign(binding ? binding->GetSections().size() : 0, 1u);
            GeometryBuffer::UpdateVertices(vertices.data(), base_offset, static_cast<uint32_t>(vertices.size()), true);
        }
        MarkBlasNeedsRefit(mesh);
        if (!m_late_placement)
            FinalizePlacement();
    }

    void Animator::Remove()
    {
        m_initial_clip.clear();
        Stop();
        // Stop can queue the bind pose while a world animation batch is open.
        skinning_jobs.erase(remove_if(skinning_jobs.begin(), skinning_jobs.end(),
            [this](const SkinningJob& job) { return job.animator == this; }), skinning_jobs.end());
        // the renders go back to the box of their own mesh, nothing poses them from here on
        if (m_mesh && m_skin_published)
        {
            for (Render* render : ResolveSkinRenders(m_mesh))
            {
                render->ClearBoundingBoxOverride();
            }
        }
        m_mesh = nullptr;
        m_skin_published = false;
        m_last_skinned_mesh = nullptr;
        m_last_excluded_global_matrices.clear();
        m_last_skinned_sections.clear();
        m_skin_render_ids.clear();
        m_skin_renders_mesh = nullptr;
        m_bind_vertices.clear();
        m_skin_bind_cache.clear();
        m_skinned_vertices.clear();
        m_anim_pose.clear();
        m_anim_pose_previous.clear();
        m_inertializer.Reset();
        m_global_matrices.clear();
        m_skin_matrices.clear();
        m_joint_entities.clear();
        m_bind_entity_poses.clear();
        m_hand_l = {};
        m_hand_r = {};
        m_bind_captured = false;
        m_joints_resolved = false;
        m_joints_resolve_attempted = false;
        m_hands_attached = false;
        m_hands_attach_attempted = false;
        m_dynamic_blas_ready = false;
        m_foot_ik_resolved = false;
        m_foot_ik_blend = 0.0f;
        m_foot_ik_ground_offset = 0.0f;
        m_foot_ik_pelvis_offset = 0.0f;
        m_foot_ik_support_ground_y = 0.0f;
        m_foot_ik_has_support = false;
        m_foot_ik_l = {};
        m_foot_ik_r = {};
        for (LimbIk& target : m_limb_ik)
        {
            target = {};
        }
        m_limb_ik_resolved = false;
        for (HandGrip& grip : m_grips)
            grip = {};
        ResetSkinnedCloth();
        ResetProceduralEyes();
    }

    Mesh* Animator::ResolveMesh()
    {
        if (m_mesh && m_mesh->GetSkeleton() && m_mesh->GetAnimationClipCount() > 0)
        {
            return m_mesh;
        }

        vector<Entity*> nodes;
        nodes.push_back(GetEntity());
        GetEntity()->GetDescendants(&nodes);

        for (Entity* node : nodes)
        {
            if (!node)
            {
                continue;
            }

            Render* render = node->GetComponent<Render>();
            if (!render)
            {
                continue;
            }

            Mesh* mesh = render->GetMesh();
            if (mesh && mesh->GetSkeleton() && mesh->GetAnimationClipCount() > 0)
            {
                m_mesh = mesh;
                return m_mesh;
            }
        }

        return nullptr;
    }

    static int score_joint_entity(Entity* entity)
    {
        if (!entity)
        {
            return -1000;
        }

        int score = static_cast<int>(entity->GetChildrenCount()) * 10;
        // mesh leaves are usually renderables with no children
        if (entity->GetComponent<Render>() && entity->GetChildrenCount() == 0)
        {
            score -= 50;
        }
        return score;
    }

    Entity* Animator::FindJointEntity(Entity* parent, const string& name) const
    {
        if (!parent || name.empty())
        {
            return nullptr;
        }

        vector<Entity*> matches;
        for (Entity* child : parent->GetChildren())
        {
            if (child && child->GetObjectName() == name)
            {
                matches.push_back(child);
            }
        }

        if (matches.empty())
        {
            vector<Entity*> descendants;
            parent->GetDescendants(&descendants);
            for (Entity* node : descendants)
            {
                if (node && node->GetObjectName() == name)
                {
                    matches.push_back(node);
                }
            }
        }

        if (matches.empty())
        {
            return nullptr;
        }

        Entity* best = matches[0];
        int best_score = score_joint_entity(best);
        for (size_t i = 1; i < matches.size(); ++i)
        {
            const int score = score_joint_entity(matches[i]);
            if (score > best_score)
            {
                best_score = score;
                best = matches[i];
            }
        }

        return best;
    }

    Entity* Animator::FindJointByName(const Skeleton& skeleton, const string& name) const
    {
        const int32_t index = FindJointIndex(skeleton, name);
        if (index < 0 || static_cast<size_t>(index) >= m_joint_entities.size())
        {
            return nullptr;
        }

        return m_joint_entities[static_cast<size_t>(index)];
    }

    int32_t Animator::FindJointIndex(const Skeleton& skeleton, const string& name) const
    {
        if (name.empty() || skeleton.joint_names.size() != skeleton.joint_count)
        {
            return -1;
        }

        for (uint32_t i = 0; i < skeleton.joint_count; ++i)
        {
            if (skeleton.joint_names[i] == name)
            {
                return static_cast<int32_t>(i);
            }
        }

        string needle = name;
        transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
        for (uint32_t i = 0; i < skeleton.joint_count; ++i)
        {
            string hay = skeleton.joint_names[i];
            transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
            if (hay == needle)
            {
                return static_cast<int32_t>(i);
            }
        }

        return -1;
    }

    void Animator::ResolveFootIkJoints(const Skeleton& skeleton)
    {
        m_foot_ik_l.thigh = FindJointIndex(skeleton, "thigh.l");
        m_foot_ik_l.calf  = FindJointIndex(skeleton, "calf.l");
        m_foot_ik_l.foot  = FindJointIndex(skeleton, "foot.l");
        m_foot_ik_l.ball  = FindJointIndex(skeleton, "ball.l");
        m_foot_ik_r.thigh = FindJointIndex(skeleton, "thigh.r");
        m_foot_ik_r.calf  = FindJointIndex(skeleton, "calf.r");
        m_foot_ik_r.foot  = FindJointIndex(skeleton, "foot.r");
        m_foot_ik_r.ball  = FindJointIndex(skeleton, "ball.r");

        if (m_foot_ik_l.thigh < 0)
        {
            m_foot_ik_l.thigh = FindJointIndex(skeleton, "UpperLeg.L");
        }
        if (m_foot_ik_l.calf < 0)
        {
            m_foot_ik_l.calf = FindJointIndex(skeleton, "LowerLeg.L");
        }
        if (m_foot_ik_l.foot < 0)
        {
            m_foot_ik_l.foot = FindJointIndex(skeleton, "Foot.L");
        }
        if (m_foot_ik_r.thigh < 0)
        {
            m_foot_ik_r.thigh = FindJointIndex(skeleton, "UpperLeg.R");
        }
        if (m_foot_ik_r.calf < 0)
        {
            m_foot_ik_r.calf = FindJointIndex(skeleton, "LowerLeg.R");
        }
        if (m_foot_ik_r.foot < 0)
        {
            m_foot_ik_r.foot = FindJointIndex(skeleton, "Foot.R");
        }

        // generic fallback so foot ik survives any rig, not just the two naming conventions above.
        // twist joints are excluded, they sit on the same limb and would win the name match
        {
            static const vector<const char*> thigh_words = { "upperleg", "upleg", "thigh" };
            static const vector<const char*> calf_words  = { "lowerleg", "calf", "shin", "leg" };
            static const vector<const char*> foot_words  = { "foot", "ankle" };
            static const vector<const char*> ball_words  = { "toebase", "ball", "toe" };
            static const vector<const char*> no_twist    = { "twist" };
            static const vector<const char*> no_upper    = { "twist", "upperleg", "upleg", "thigh" };
            static const vector<const char*> no_toe      = { "twist", "toe", "ball" };
            static const vector<const char*> no_end      = { "twist", "end" };

            struct RoleLookup
            {
                int32_t* target;
                const vector<const char*>* include;
                const vector<const char*>* exclude;
                bool left;
            };

            const RoleLookup lookups[] =
            {
                { &m_foot_ik_l.thigh, &thigh_words, &no_twist, true  },
                { &m_foot_ik_l.calf,  &calf_words,  &no_upper, true  },
                { &m_foot_ik_l.foot,  &foot_words,  &no_toe,   true  },
                { &m_foot_ik_l.ball,  &ball_words,  &no_end,   true  },
                { &m_foot_ik_r.thigh, &thigh_words, &no_twist, false },
                { &m_foot_ik_r.calf,  &calf_words,  &no_upper, false },
                { &m_foot_ik_r.foot,  &foot_words,  &no_toe,   false },
                { &m_foot_ik_r.ball,  &ball_words,  &no_end,   false }
            };

            for (const RoleLookup& lookup : lookups)
            {
                if (*lookup.target < 0)
                {
                    *lookup.target = find_joint_by_role(
                        skeleton, *lookup.include, *lookup.exclude, lookup.left);
                }
            }
        }

        // bind pose in skeleton space (same space as animated globals).
        // do not take the first skin section ibm blindly: multi-primitive meshes
        // leave unused bones as identity, which makes toes map to up.
        auto bind_matrix = [&](const uint32_t bone_index) -> Matrix
        {
            if (m_mesh && m_mesh->GetSkeletalMeshBinding())
            {
                for (const SkeletalMeshSection& section : m_mesh->GetSkeletalMeshBinding()->GetSections())
                {
                    if (bone_index >= section.inverse_bind_matrices.size())
                    {
                        continue;
                    }

                    const Matrix& ibm = section.inverse_bind_matrices[bone_index];
                    if (ibm == Matrix::Identity)
                    {
                        continue;
                    }

                    return ibm.Inverted();
                }
            }

            if (bone_index < skeleton.bind_global_matrices.size())
            {
                return skeleton.bind_global_matrices[bone_index];
            }

            return Matrix::Identity;
        };

        m_foot_ik_resolved =
            m_foot_ik_l.thigh >= 0 && m_foot_ik_l.calf >= 0 && m_foot_ik_l.foot >= 0 &&
            m_foot_ik_r.thigh >= 0 && m_foot_ik_r.calf >= 0 && m_foot_ik_r.foot >= 0;

        // the bind sole is the clip floor, the mesh knows it best, the ankle joint is the fallback
        float min_sole_y = 0.0f;
        bool have_sole = false;
        if (!m_bind_vertices.empty())
        {
            min_sole_y = m_bind_vertices[0].pos[1];
            for (size_t i = 1; i < m_bind_vertices.size(); ++i)
            {
                min_sole_y = min(min_sole_y, m_bind_vertices[i].pos[1]);
            }
            have_sole = true;
        }
        if (m_foot_ik_resolved && !have_sole)
        {
            const float foot_l = bind_matrix(static_cast<uint32_t>(m_foot_ik_l.foot)).GetTranslation().y;
            const float foot_r = bind_matrix(static_cast<uint32_t>(m_foot_ik_r.foot)).GetTranslation().y;
            min_sole_y = min(foot_l, foot_r) - 0.11f;
            have_sole = true;
        }

        auto cache_bind = [&](FootIkLeg& leg)
        {
            if (leg.foot < 0)
            {
                return;
            }

            const Vector3 foot_pos = bind_matrix(static_cast<uint32_t>(leg.foot)).GetTranslation();

            // flat footed ankle height above the sole, the clip raising the ankle past this is a lift
            leg.ankle_height = clamp(foot_pos.y - min_sole_y, 0.05f, 0.25f);

            // knee bend side from bind: offset of calf from thigh->foot axis
            leg.knee_pole_bind = Vector3(0.0f, 0.0f, -1.0f);
            if (leg.thigh >= 0 && leg.calf >= 0)
            {
                const Vector3 hip = bind_matrix(static_cast<uint32_t>(leg.thigh)).GetTranslation();
                const Vector3 knee = bind_matrix(static_cast<uint32_t>(leg.calf)).GetTranslation();
                Vector3 axis = foot_pos - hip;
                if (axis.LengthSquared() > 1.0e-8f)
                {
                    axis.Normalize();
                    Vector3 knee_off = knee - hip;
                    knee_off = knee_off - axis * knee_off.Dot(axis);
                    if (knee_off.LengthSquared() > 1.0e-8f)
                    {
                        leg.knee_pole_bind = knee_off.Normalized();
                    }

                    // bind legs are near straight so the knee offset is mostly noise, the kneecap faces
                    // the toes, which the bind pose states clearly
                    leg.has_kneecap = false;
                    Vector3 kneecap = leg.knee_pole_bind;
                    if (leg.ball >= 0)
                    {
                        Vector3 toe = bind_matrix(static_cast<uint32_t>(leg.ball)).GetTranslation() - foot_pos;
                        toe = toe - axis * toe.Dot(axis);
                        if (toe.LengthSquared() > 1.0e-6f)
                        {
                            kneecap = toe.Normalized();
                        }
                    }
                    const Quaternion thigh_rotation = bind_matrix(static_cast<uint32_t>(leg.thigh)).GetRotation();
                    leg.kneecap_thigh_local = (thigh_rotation.Inverse() * kneecap).Normalized();
                    leg.has_kneecap = true;
                }
            }
        };

        cache_bind(m_foot_ik_l);
        cache_bind(m_foot_ik_r);

        // offset so bind soles sit on y=0, never lower the character
        m_foot_ik_ground_offset = have_sole ? max(0.0f, -min_sole_y) : 0.0f;
    }

    void Animator::UpdateFootIkLegTarget(
        const vector<Matrix>& globals,
        FootIkLeg& leg,
        const Matrix& model_to_world,
        const Matrix& world_to_model,
        Entity* ignore_entity
    )
    {
        leg.ground_hit = false;
        if (leg.thigh < 0 || leg.calf < 0 || leg.foot < 0)
        {
            return;
        }

        const float dt = static_cast<float>(Timer::GetDeltaTimeSec());
        const float dt_clamped = dt > 0.0f ? dt : 0.016f;
        const float blend = 1.0f - expf(-10.0f * dt_clamped);

        const uint32_t foot_i = static_cast<uint32_t>(leg.foot);
        const Vector3 foot_model = globals[foot_i].GetTranslation();
        const Vector3 foot_world = model_to_world * foot_model;

        // Probe ahead of a swinging boot so the knee starts to lift before
        // its toe reaches a riser. Keep both rays still during support.
        Vector3 lead = Vector3::Zero;
        if (leg.has_smooth)
        {
            Vector3 velocity = (foot_world - leg.previous_ankle) / dt_clamped;
            velocity.y = 0.0f;
            const float speed = velocity.Length();
            if (speed > 0.6f)
                lead = velocity * (min(0.34f, (speed - 0.6f) * 0.10f) / speed);
        }
        leg.previous_ankle = foot_world;

        // the clip was authored on a flat floor, the bind sole marks where that floor sits in model
        // space, the root is raised by the same offset so on level ground the two coincide
        const float clip_floor_y = -m_foot_ik_ground_offset;

        // how planted the clip has this foot, read off its height above the flat footed ankle. heel
        // strike, heel off and the toe drag after it all sit inside the first band and stay planted,
        // a clear swing is past the second. this is a clip fact, no ray involved, so a foot swinging
        // over a step never gets pulled down onto it
        constexpr float plant_band = 0.06f;
        constexpr float swing_band = 0.18f;
        const float ankle_rise = (foot_model.y - clip_floor_y) - leg.ankle_height;
        const float plant = 1.0f - clamp(
            (ankle_rise - plant_band) / (swing_band - plant_band),
            0.0f,
            1.0f
        );

        constexpr float ray_up = 0.8f;
        constexpr float ray_down = 1.5f;
        constexpr float max_lift = 0.5f;
        constexpr float max_drop = 0.35f;
        // past the ball joint to the tip of the shoe
        constexpr float toe_reach = 0.07f;
        // toe hit this far off the heel plane is a step edge, not a slope
        constexpr float edge_tolerance = 0.03f;

        auto cast_down = [&](const Vector3& from_world, PhysicsRaycastHit& out) -> bool
        {
            if (!PhysicsWorld::RaycastStatic(from_world + Vector3::Up * ray_up, -Vector3::Up, ray_up + ray_down, out, ignore_entity))
            {
                return false;
            }
            if (out.normal.y < 0.0f)
                out.normal = -out.normal;
            // Vertical risers cannot support a foot.
            return out.normal.y >= 0.5f;
        };

        // the sole spans heel to toe, one ray under the ankle lets the toes sink into a step the heel
        // is still in front of, so probe both ends
        PhysicsRaycastHit heel_hit;
        const bool heel_ok = cast_down(foot_world + lead, heel_hit);

        PhysicsRaycastHit toe_hit;
        bool toe_ok = false;
        if (leg.ball >= 0)
        {
            const Vector3 ball_world = model_to_world * globals[static_cast<uint32_t>(leg.ball)].GetTranslation();
            Vector3 forward = ball_world - foot_world;
            forward.y = 0.0f;
            if (forward.LengthSquared() > 1.0e-6f)
            {
                // At toe-off, a nearly vertical shoe has no reliable heading.
                const float reach = toe_reach / max(forward.Length(), toe_reach);
                toe_ok = cast_down(ball_world + forward * reach + lead, toe_hit);
            }
        }

        float ground_y = 0.0f;
        Vector3 ground_n = Vector3::Up;
        if (heel_ok && toe_ok)
        {
            // on one plane (flat or slope) the heel carries the ankle and the tilt brings the toes
            // along, across a step edge the sole rests on whichever end is higher and stays level
            const Vector3 n = heel_hit.normal;
            const float dx = toe_hit.position.x - heel_hit.position.x;
            const float dz = toe_hit.position.z - heel_hit.position.z;
            const float plane_y = n.y > 0.2f ? heel_hit.position.y - (n.x * dx + n.z * dz) / n.y : heel_hit.position.y;
            if (fabsf(toe_hit.position.y - plane_y) <= edge_tolerance)
            {
                ground_y = heel_hit.position.y;
                ground_n = heel_hit.normal;
            }
            else if (toe_hit.position.y > heel_hit.position.y)
            {
                ground_y = toe_hit.position.y;
                ground_n = toe_hit.normal;
            }
            else
            {
                ground_y = heel_hit.position.y;
                ground_n = heel_hit.normal;
            }
        }
        else if (heel_ok || toe_ok)
        {
            const PhysicsRaycastHit& hit = heel_ok ? heel_hit : toe_hit;
            ground_y = hit.position.y;
            ground_n = hit.normal;
        }

        leg.ground_hit = heel_ok || toe_ok;
        if (leg.ground_hit)
        {
            leg.ground_y_world = ground_y;
        }
        else
        {
            // nothing under the foot, ease back to the clip floor so the leg plays untouched
            ground_y = (model_to_world * Vector3(0.0f, clip_floor_y, 0.0f)).y;
            ground_n = Vector3::Up;
        }

        // no ground, nothing to adapt to, let the clip through
        const float plant_target = leg.ground_hit ? plant : 0.0f;
        const bool had_sole = leg.has_smooth;

        if (!leg.has_smooth)
        {
            leg.smooth_ground_y_world = ground_y;
            leg.ground_velocity = 0.0f;
            leg.bend_correction = 0.0f;
            leg.previous_bend = 0.0f;
            leg.smooth_normal = ground_n;
            leg.smooth_plant = 0.0f;
            leg.has_smooth = true;
        }

        // the ground is smoothed in world space, a planted foot keeps its ground while the root climbs,
        // smoothing a root relative lift instead let the foot float off the step for a tenth of a second.
        // rising ground is taken faster so a swinging toe clears the step nose
        // Critically damp the step response. A single ray changing treads
        // should not move the ankle by half a riser on the next frame.
        const float error = leg.smooth_ground_y_world - ground_y;
        const float rate = error < 0.0f ? 31.0f : 23.0f;
        const float decay = expf(-rate * dt_clamped);
        const float change = (leg.ground_velocity + rate * error) * dt_clamped;
        leg.smooth_ground_y_world = ground_y + (error + change) * decay;
        leg.ground_velocity = (leg.ground_velocity - rate * change) * decay;
        leg.smooth_normal = Vector3::Lerp(leg.smooth_normal, ground_n, blend).Normalized();
        leg.smooth_plant += (plant_target - leg.smooth_plant) * blend;

        // the clip already puts the foot on its own floor, the ik adds only the difference to the real
        // ground under it. zero on level ground, so nothing lags, slides or flattens there
        const Vector3 ground_world = Vector3(foot_world.x, leg.smooth_ground_y_world, foot_world.z);
        leg.smooth_lift = clamp((world_to_model * ground_world).y - clip_floor_y, -max_drop, max_lift);

        Vector3 n = (world_to_model * leg.smooth_normal) - (world_to_model * Vector3::Zero);
        leg.normal_model = n.LengthSquared() > 1.0e-10f ? n.Normalized() : Vector3::Up;

        // a swinging foot keeps any lift that raises it, so it clears higher ground instead of passing
        // through the riser, but is only pulled down onto lower ground as it plants
        const float lift = leg.smooth_lift >= 0.0f ? leg.smooth_lift : leg.smooth_lift * leg.smooth_plant;

        // sampled before the pelvis moves, the foot must end up here no matter what the pelvis does
        leg.target_model = foot_model + Vector3::Up * lift;
        const Vector3 sole = model_to_world * (leg.target_model - Vector3::Up * leg.ankle_height);
        OceanWake::DisplaceFoot(had_sole ? leg.previous_sole : sole + Vector3::Up, sole);
        leg.previous_sole = sole;
    }

    bool Animator::SolveFootIkLeg(
        const Skeleton& skeleton,
        vector<Matrix>& local_matrices,
        const vector<Matrix>& globals,
        FootIkLeg& leg
    )
    {
        // the target already fades a swinging foot's downward lift, so the chain itself runs at full
        // weight, only the slope tilt of the sole scales with how planted the foot is
        const float weight = m_foot_ik_weight * m_foot_ik_blend;
        if (leg.thigh < 0 || leg.calf < 0 || leg.foot < 0 || weight <= 0.001f)
        {
            return false;
        }

        const uint32_t foot_i = static_cast<uint32_t>(leg.foot);
        const uint32_t calf_i = static_cast<uint32_t>(leg.calf);
        const uint32_t thigh_i = static_cast<uint32_t>(leg.thigh);
        const Vector3 foot_model = globals[foot_i].GetTranslation();
        const Vector3 knee_model = globals[calf_i].GetTranslation();
        const Vector3 thigh_model = globals[thigh_i].GetTranslation();
        // the pelvis edit only translates, so this is the clip's sole orientation
        const Quaternion clip_foot_rotation = globals[foot_i].GetRotation();

        // On flat ground leave the authored leg alone, including heel strike.
        const Vector3 correction = leg.target_model - foot_model;
        const bool flat_normal = leg.normal_model.Dot(Vector3::Up) > 0.99999f;
        if (correction.LengthSquared() < 1.0e-6f && flat_normal && fabsf(leg.bend_correction) < 0.001f)
        {
            leg.bend_correction = 0.0f;
            leg.previous_bend = 0.0f;
            return false;
        }

        const Vector3 clip_leg = foot_model - thigh_model;
        const Vector3 target = leg.target_model - thigh_model;
        const Vector3 upper = knee_model - thigh_model;
        const float a = upper.Length();
        const float b = (foot_model - knee_model).Length();
        if (clip_leg.LengthSquared() < 1.0e-6f || target.LengthSquared() < 1.0e-6f || a * b < 1.0e-6f)
            return false;

        // Measure the hinge in the original pose. Projecting the knee onto
        // the new hip-to-ankle line can flip it as a foot clears a step.
        const Vector3 clip_axis = clip_leg.Normalized();
        const Vector3 axis = target.Normalized();
        const Vector3 clip_bend = upper - clip_axis * upper.Dot(clip_axis);
        Vector3 prefer = leg.has_kneecap ? globals[thigh_i].GetRotation() * leg.kneecap_thigh_local : leg.knee_pole_bind;
        prefer = prefer - clip_axis * prefer.Dot(clip_axis);
        if (prefer.LengthSquared() < 1.0e-6f)
            prefer = clip_bend;
        if (prefer.LengthSquared() < 1.0e-6f)
            return false;
        prefer.Normalize();
        if (clip_bend.Dot(prefer) > 0.0f)
        {
            const float trust = clamp((clip_bend.Length() - 0.015f) / 0.045f, 0.0f, 1.0f);
            prefer = Vector3::Lerp(prefer, clip_bend.Normalized(), trust);
        }
        const Vector3 pole_model = thigh_model + Quaternion::FromRotation(clip_axis, axis) * prefer;

        // Near full extension, millimetres of vertical error become tens of
        // degrees of knee motion. Limit only the terrain correction in angle
        // space. The stride itself still plays at its original speed.
        const auto bend = [a, b](float distance_squared)
        {
            return acosf(clamp((distance_squared - a*a - b*b) / (2.0f*a*b), -1.0f, 1.0f));
        };
        const float clip_angle = bend(clip_leg.LengthSquared());
        const float target_angle = max(bend(target.LengthSquared()), min(clip_angle, 0.12f));
        const float dt = static_cast<float>(Timer::GetDeltaTimeSec());
        const float last = leg.previous_bend > 0.0f ? leg.previous_bend : clip_angle;
        const float limit = max(6.0f * dt, fabsf(clip_angle - (last - leg.bend_correction)));
        const float angle = clamp(target_angle, last - limit, last + limit);
        leg.previous_bend = angle;
        leg.bend_correction = angle - clip_angle;
        const float reach = sqrtf(max(0.0f, a*a + b*b + 2.0f*a*b*cosf(angle)));
        const Vector3 ankle = thigh_model + axis * reach;

        if (!animation_ik::SolveTwoBone(
            skeleton,
            local_matrices,
            thigh_i,
            calf_i,
            foot_i,
            ankle,
            pole_model,
            weight))
        {
            return false;
        }

        animation_ik::PlantFoot(
            skeleton,
            local_matrices,
            foot_i,
            clip_foot_rotation,
            leg.normal_model,
            leg.smooth_plant * weight
        );
        return true;
    }

    void Animator::ApplyFootIk(
        const Skeleton& skeleton,
        vector<Matrix>& local_matrices
    )
    {
        const float ik_dt = static_cast<float>(Timer::GetDeltaTimeSec());
        const float ik_dt_clamped = ik_dt > 0.0f ? ik_dt : 0.016f;

        // ease the master weight, the lua toggles ik on every takeoff and landing and a hard switch
        // drops the leg corrections in a single frame
        const float want = (m_foot_ik_enabled && m_foot_ik_weight > 0.0f) ? 1.0f : 0.0f;
        m_foot_ik_blend += (want - m_foot_ik_blend) * (1.0f - expf(-8.0f * ik_dt_clamped));

        if (m_foot_ik_blend <= 0.002f)
        {
            m_foot_ik_blend = 0.0f;
            m_foot_ik_has_support = false;
            m_foot_ik_root_previous_valid = false;
            // next enable re-seeds the smoothing from the live foot instead of a stale target
            m_foot_ik_l.has_smooth = false;
            m_foot_ik_r.has_smooth = false;
            m_foot_ik_l.smooth_plant = 0.0f;
            m_foot_ik_r.smooth_plant = 0.0f;

            const float blend = 1.0f - expf(-6.0f * ik_dt_clamped);
            m_foot_ik_pelvis_offset += (0.0f - m_foot_ik_pelvis_offset) * blend;
            if (fabsf(m_foot_ik_pelvis_offset) > 1.0e-4f && !local_matrices.empty())
            {
                const Vector3 t = local_matrices[0].GetTranslation();
                local_matrices[0] = Matrix(
                    Vector3(t.x, t.y + m_foot_ik_pelvis_offset, t.z),
                    local_matrices[0].GetRotation(),
                    local_matrices[0].GetScale()
                );
            }
            return;
        }

        if (!m_foot_ik_resolved)
        {
            ResolveFootIkJoints(skeleton);
            if (!m_foot_ik_resolved)
            {
                return;
            }
        }

        Entity* root = GetEntity();
        if (!root)
        {
            return;
        }

        // The last time the feet touched ground can be before a drive or
        // teleport. Never blend the previous floor height into a new location.
        const Vector3 root_position = root->GetPosition();
        if (m_foot_ik_root_previous_valid && Vector3::DistanceSquared(m_foot_ik_root_previous, root_position) > 2.0f * 2.0f)
        {
            m_foot_ik_l.has_smooth = false;
            m_foot_ik_r.has_smooth = false;
            m_foot_ik_pelvis_offset = 0.0f;
            m_foot_ik_root_previous_valid = false;
        }

        const Matrix model_to_world = root->GetMatrix();
        const Matrix world_to_model = model_to_world.Inverted();

        // both legs read the same pose, walk the hierarchy once instead of once per leg
        m_ik_globals.resize(skeleton.joint_count);
        skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);

        UpdateFootIkLegTarget(
            m_ik_globals, m_foot_ik_l, model_to_world, world_to_model, root);
        UpdateFootIkLegTarget(
            m_ik_globals, m_foot_ik_r, model_to_world, world_to_model, root);

        // support = lowest ground under either foot (split steps stay on the lower one)
        m_foot_ik_has_support = false;
        m_foot_ik_support_ground_y = 0.0f;
        if (m_foot_ik_l.ground_hit || m_foot_ik_r.ground_hit)
        {
            if (m_foot_ik_l.ground_hit && m_foot_ik_r.ground_hit)
            {
                m_foot_ik_support_ground_y = min(
                    m_foot_ik_l.ground_y_world,
                    m_foot_ik_r.ground_y_world
                );
            }
            else
            {
                m_foot_ik_support_ground_y = m_foot_ik_l.ground_hit
                    ? m_foot_ik_l.ground_y_world
                    : m_foot_ik_r.ground_y_world;
            }
            m_foot_ik_has_support = true;
        }

        // the pelvis follows the lower planted foot, a foot the clip is lifting hands its say over to
        // the other one gradually so the body never jumps when a foot leaves the ground
        const float lift_l = m_foot_ik_l.smooth_lift;
        const float lift_r = m_foot_ik_r.smooth_lift;
        const float ask_l = lift_r + (lift_l - lift_r) * m_foot_ik_l.smooth_plant;
        const float ask_r = lift_l + (lift_r - lift_l) * m_foot_ik_r.smooth_plant;
        const float pelvis_target = min(ask_l, ask_r) * m_foot_ik_weight * m_foot_ik_blend;

        // the root climbs steps at its own rate, carry the offset across that move so the body keeps its
        // world height and only eases toward the feet, a teleport is not carried
        // while ik fades out for a jump the body must leave with the root, so only carry when enabled
        if (m_foot_ik_root_previous_valid && m_foot_ik_enabled)
        {
            const float root_rise = -(world_to_model * m_foot_ik_root_previous).y;
            if (fabsf(root_rise) < 0.5f)
            {
                m_foot_ik_pelvis_offset = clamp(m_foot_ik_pelvis_offset - root_rise, -0.6f, 0.6f);
            }
        }
        m_foot_ik_root_previous = root_position;
        m_foot_ik_root_previous_valid = true;

        const float blend = 1.0f - expf(-10.0f * ik_dt_clamped);
        m_foot_ik_pelvis_offset += (pelvis_target - m_foot_ik_pelvis_offset) * blend;

        if (!local_matrices.empty() && fabsf(m_foot_ik_pelvis_offset) > 1.0e-5f)
        {
            const Vector3 t = local_matrices[0].GetTranslation();
            local_matrices[0] = Matrix(
                Vector3(t.x, t.y + m_foot_ik_pelvis_offset, t.z),
                local_matrices[0].GetRotation(),
                local_matrices[0].GetScale()
            );
        }

        // the legs are sibling chains, so one refresh after the pelvis edit serves both solves
        skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
        SolveFootIkLeg(skeleton, local_matrices, m_ik_globals, m_foot_ik_l);
        SolveFootIkLeg(skeleton, local_matrices, m_ik_globals, m_foot_ik_r);
    }

    void Animator::SetLimbIk(IkLimb limb, const Vector3& position, const Quaternion& rotation, float weight)
    {
        if (limb >= IkLimb::Count)
        {
            return;
        }

        LimbIk& target  = m_limb_ik[static_cast<size_t>(limb)];
        target.position = position;
        target.rotation = rotation;
        target.weight   = clamp(weight, 0.0f, 1.0f);
    }

    float Animator::GetClipDuration(const string& name)
    {
        Mesh* mesh = ResolveMesh();
        if (!mesh)
        {
            return 0.0f;
        }
        for (const AnimationClip& clip : mesh->GetAnimationClips())
        {
            if (clip.name == name)
            {
                return clip.duration_seconds;
            }
        }
        return 0.0f;
    }

    void Animator::SetTime(float seconds)
    {
        float duration = 0.0f;
        Mesh* mesh     = ResolveMesh();
        if (mesh && m_clip_index >= 0 && m_clip_index < static_cast<int32_t>(mesh->GetAnimationClipCount()))
        {
            duration = mesh->GetAnimationClips()[m_clip_index].duration_seconds;
        }
        // a one shot stops when it reaches its end, a scrubbed clip has to stay alive on its last frame
        const float last    = m_loop ? duration : max(duration - 1.0e-4f, 0.0f);
        m_time              = duration > 0.0f ? clamp(seconds, 0.0f, last) : max(seconds, 0.0f);
        m_edit_pose_applied = false;
    }

    void Animator::SetLimbIkPole(IkLimb limb, const Vector3& pole)
    {
        if (limb >= IkLimb::Count)
        {
            return;
        }

        LimbIk& target  = m_limb_ik[static_cast<size_t>(limb)];
        target.pole     = pole;
        target.has_pole = true;
    }

    void Animator::SetArmRelax(IkLimb limb, float relax)
    {
        if (limb == IkLimb::HandLeft || limb == IkLimb::HandRight)
        {
            m_limb_ik[static_cast<size_t>(limb)].relax = clamp(relax, 0.0f, 1.0f);
        }
    }

    void Animator::SetHandGrip(IkLimb limb, float tube_radius, float closure, float weight, float rim_radius)
    {
        if (limb != IkLimb::HandLeft && limb != IkLimb::HandRight)
            return;

        HandGrip& grip = m_grips[limb == IkLimb::HandLeft ? 0 : 1];
        grip.weight = clamp(weight, 0.0f, 1.0f);
        grip.closure = clamp(closure, 0.0f, 1.0f);
        if (grip.weight <= 0.0f)
            return;

        const Skeleton* skeleton = GetSkeleton();
        if (!skeleton || skeleton->bind_global_matrices.size() != skeleton->joint_count ||
            skeleton->joint_names.size() != skeleton->joint_count || skeleton->joint_count == 0 ||
            !std::isfinite(tube_radius) || !std::isfinite(rim_radius) || tube_radius <= 0.0f || rim_radius <= 0.0f)
        {
            grip.weight = 0.0f;
            return;
        }

        // Compare the actual displacement at the outside fingers. A large
        // radius change on a flat section can move the pads by mere microns.
        constexpr float half_span = 0.035f;
        constexpr float tolerance = 0.0001f;
        if (grip.skeleton == skeleton && std::abs(tube_radius - grip.tube_radius) < tolerance &&
            (grip.rim_radius == rim_radius || std::abs(steering_grip::rim_inset(rim_radius, half_span) -
                                                      steering_grip::rim_inset(grip.rim_radius, half_span)) < tolerance))
            return;

        grip.tube_radius = tube_radius;
        grip.rim_radius = rim_radius;
        BuildHandGrip(*skeleton, grip, limb == IkLimb::HandLeft);
    }

    // In the driver's T pose X runs along the fingers, Y out of
    // the back of the hand. Each phalanx follows a tangent to the rim plus its own pad.
    void Animator::BuildHandGrip(const Skeleton& skeleton, HandGrip& grip, bool left)
    {
        // A non-circular rim changes curvature during a turn. Resolve the
        // names just once, keeping partial digits entirely under clip control.
        if (grip.skeleton != &skeleton)
        {
            grip.skeleton = &skeleton;
            const string suffix = left ? ".l" : ".r";
            grip.wrist = FindJointIndex(skeleton, "hand" + suffix);
            const char* digits[] = { "index", "middle", "ring", "pinky", "thumb" };
            for (int digit = 0; digit < 5; ++digit)
            {
                HandGrip::Joint* chain = grip.joints + digit * 3;
                for (int i = 0; i < 3; ++i)
                    chain[i].index = FindJointIndex(skeleton, string(digits[digit]) + "_0" + to_string(i + 1) + suffix);
                if (grip.wrist < 0 || chain[0].index < 0 || chain[1].index < 0 || chain[2].index < 0)
                    chain[0].index = chain[1].index = chain[2].index = -1;
            }
        }
        if (grip.wrist < 0)
            return;

        const auto& bind = skeleton.bind_global_matrices;
        const Matrix& wrist = bind[grip.wrist];
        const float side = left ? 1.0f : -1.0f;
        for (int digit = 0; digit < 5; ++digit)
        {
            const bool thumb = digit == 4;
            HandGrip::Joint* chain = grip.joints + digit * 3;
            if (chain[0].index < 0)
                continue;

            Vector3 p = steering_grip::knuckle(bind[chain[0].index].GetTranslation() - wrist.GetTranslation(), side, grip.tube_radius);
            Quaternion parent = wrist.GetRotation();
            Quaternion carry = Quaternion::Identity;
            for (int i = 0; i < 3; ++i)
            {
                const Matrix& bone = bind[chain[i].index];
                // No fingertip joint. Continue the preceding phalanx in the bind
                // pose, since the tip's local up axis can point out of the skin.
                const int start = min(i, 1);
                const Vector3 segment = bind[chain[start + 1].index].GetTranslation() - bind[chain[start].index].GetTranslation();
                const Vector3 tangent = steering_grip::wrap(p, grip.rim_radius, grip.tube_radius, thumb, i);
                const Vector3 direction = steering_grip::bind_direction(tangent, side);
                carry = Quaternion::FromRotation(carry * segment, direction) * carry;
                const Quaternion turned = carry * bone.GetRotation();
                chain[i].closed = parent.Inverse() * turned;
                parent = turned;
                p += tangent * segment.Length();
            }
        }
    }

    Animator::HandGesture* Animator::BuildHandPose(IkLimb limb, HandPose pose)
    {
        const Skeleton* skeleton = GetSkeleton();
        if ((limb != IkLimb::HandLeft && limb != IkLimb::HandRight) || pose == HandPose::None || pose >= HandPose::Count ||
            !skeleton || skeleton->bind_global_matrices.size() != skeleton->joint_count || skeleton->joint_names.size() != skeleton->joint_count)
        {
            return nullptr;
        }
        const bool left      = limb == IkLimb::HandLeft;
        HandGesture& gesture = m_gestures[left ? 0 : 1];
        if (gesture.skeleton == skeleton && gesture.pose == pose)
        {
            return &gesture;
        }
        const string suffix = left ? ".l" : ".r";
        const int32_t wrist = FindJointIndex(*skeleton, "hand" + suffix);
        if (wrist < 0)
        {
            return nullptr;
        }
        gesture.skeleton = skeleton;
        gesture.pose     = pose;
        gesture.contact  = Vector3::Zero;

        // Bend of every phalanx away from the straight hand, in degrees, index to pinky.
        constexpr float bends[2][4][3] =
        {
            { { 5.0f, 16.0f, 26.0f }, { 64.0f, 142.0f, 184.0f }, { 68.0f, 150.0f, 192.0f }, { 70.0f, 152.0f, 196.0f } },
            { { 22.0f, 48.0f, 66.0f }, { 28.0f, 58.0f, 80.0f }, { 38.0f, 76.0f, 100.0f }, { 44.0f, 86.0f, 112.0f } }
        };
        const auto& bind         = skeleton->bind_global_matrices;
        const Vector3 origin     = bind[wrist].GetTranslation();
        const Quaternion palm    = bind[wrist].GetRotation();
        const float side         = left ? 1.0f : -1.0f;
        // The knob is held with the hand almost in line with the forearm. Its axis runs 25 degrees off the straight
        // hand, down into the palm, so from the index the thumb is across that axis.
        const Vector3 opposite(-side * 0.423f, -0.906f, 0.0f);
        const char* digits[]     = { "index", "middle", "ring", "pinky", "thumb" };
        Vector3 index_middle     = Vector3::Zero;
        Vector3 index_tip        = Vector3::Zero;
        const int32_t index_root = FindJointIndex(*skeleton, "index_01" + suffix);
        const int32_t pinky_root = FindJointIndex(*skeleton, "pinky_01" + suffix);
        for (int digit = 0; digit < 5; ++digit)
        {
            HandGrip::Joint* chain = gesture.joints + digit * 3;
            for (int i = 0; i < 3; ++i)
            {
                chain[i].index = FindJointIndex(*skeleton, string(digits[digit]) + "_0" + to_string(i + 1) + suffix);
            }
            if (chain[0].index < 0 || chain[1].index < 0 || chain[2].index < 0)
            {
                chain[0].index = chain[1].index = chain[2].index = -1;
                continue;
            }
            const Vector3 segments[] =
            {
                bind[chain[1].index].GetTranslation() - bind[chain[0].index].GetTranslation(),
                bind[chain[2].index].GetTranslation() - bind[chain[1].index].GetTranslation(),
                (bind[chain[2].index].GetTranslation() - bind[chain[1].index].GetTranslation()) * 0.9f // there is no fingertip joint
            };
            Vector3 p         = bind[chain[0].index].GetTranslation() - origin;
            Quaternion parent = palm;
            if (digit < 4)
            {
                const Vector3 straight(side, 0.0f, 0.0f);
                // The fingers are spread in the bind pose. A finger that curls closes that gap and leans towards the
                // thumb, otherwise it folds out past the side of the hand.
                Quaternion gather = Quaternion::Identity;
                if (digit > 0 && index_root >= 0 && pinky_root >= 0)
                {
                    const float inner       = bind[index_root].GetTranslation().z > bind[pinky_root].GetTranslation().z ? 1.0f : -1.0f;
                    const Vector3 spread    = segments[0].Normalized();
                    const Vector3 gathered  = Vector3(spread.x, spread.y, inner * 0.07f * digit).Normalized();
                    gather                  = Quaternion::FromRotation(spread, gathered);
                }
                for (int i = 0; i < 3; ++i)
                {
                    // two halves, a single shortest arc has no defined axis near half a turn
                    const float half        = bends[static_cast<int>(pose) - 1][digit][i] * 0.5f * deg_to_rad;
                    const Quaternion bend   = Quaternion::FromRotation(straight, Vector3(side * cosf(half), -sinf(half), 0.0f));
                    const Quaternion turned = bend * bend * gather * bind[chain[i].index].GetRotation();
                    chain[i].closed         = parent.Inverse() * turned;
                    parent                  = turned;
                    p                      += bend * bend * (gather * segments[i]);
                    if (digit == 0 && i == 0)
                    {
                        index_middle = p;
                    }
                }
                if (digit == 0)
                {
                    index_tip       = p;
                    gesture.contact = pose == HandPose::Pinch ? p + opposite * 0.018f : p;
                }
                continue;
            }

            // The thumb meets the index on the other side of the knob, or rests under it while it points. It bows
            // outwards by as much as the distance leaves over.
            const Vector3 target = pose == HandPose::Pinch ? index_tip + opposite * 0.036f : index_middle - Vector3(0.0f, 0.027f, 0.0f);
            const Vector3 across = target - p;
            const float distance = max(across.Length(), 0.001f);
            const Vector3 ahead  = across / distance;
            Vector3 out          = Vector3(0.0f, -1.0f, 0.0f) + ahead * ahead.y;
            out.Normalize();
            const float bow      = acosf(clamp((distance - segments[1].Length()) / (segments[0].Length() + segments[2].Length()), 0.2f, 1.0f));
            Quaternion carry     = Quaternion::Identity;
            for (int i = 0; i < 3; ++i)
            {
                const float angle       = bow * (1.0f - i);
                const Vector3 direction = ahead * cosf(angle) + out * sinf(angle);
                carry                   = Quaternion::FromRotation(carry * segments[i], direction) * carry;
                const Quaternion turned = carry * bind[chain[i].index].GetRotation();
                chain[i].closed         = parent.Inverse() * turned;
                parent                  = turned;
            }
        }
        return &gesture;
    }

    void Animator::SetHandPose(IkLimb limb, HandPose pose, float weight)
    {
        if (limb != IkLimb::HandLeft && limb != IkLimb::HandRight)
        {
            return;
        }
        if (weight <= 0.0f || pose == HandPose::None)
        {
            m_gestures[limb == IkLimb::HandLeft ? 0 : 1].weight = 0.0f;
            return;
        }
        if (HandGesture* gesture = BuildHandPose(limb, pose))
        {
            gesture->weight = min(weight, 1.0f);
        }
    }

    Vector3 Animator::GetHandPoseContact(IkLimb limb, HandPose pose)
    {
        const HandGesture* gesture = BuildHandPose(limb, pose);
        return gesture ? gesture->contact : Vector3::Zero;
    }

    void Animator::ClearLimbIk()
    {
        for (HandGesture& gesture : m_gestures)
            gesture.weight = 0.0f;
        for (HandGrip& grip : m_grips)
            grip.weight = 0.0f;
        for (LimbIk& target : m_limb_ik)
        {
            target.weight   = 0.0f;
            target.relax    = 0.0f;
            target.has_pole = false;
        }
    }

    void Animator::ResolveLimbIkJoints(const Skeleton& skeleton)
    {
        m_limb_ik_resolved = true;
        m_grip_spine = FindJointIndex(skeleton, "spine_01");

        // twist and roll joints share the limb's name, fingers hang off the hand and carry its side tag
        static const vector<const char*> upper_words = { "upperarm", "uparm", "shoulder", "arm" };
        static const vector<const char*> lower_words = { "lowerarm", "forearm", "elbow" };
        static const vector<const char*> hand_words  = { "hand", "wrist" };
        static const vector<const char*> no_upper    = { "twist", "roll", "lower", "fore", "clavicle", "collar" };
        static const vector<const char*> no_lower    = { "twist", "roll" };
        static const vector<const char*> no_finger   = { "twist", "roll", "thumb", "index", "middle", "ring", "pinky", "finger", "end" };

        for (const bool left : { true, false })
        {
            LimbIk& arm = m_limb_ik[static_cast<size_t>(left ? IkLimb::HandLeft : IkLimb::HandRight)];
            arm.upper   = find_joint_by_role(skeleton, upper_words, no_upper, left);
            arm.lower   = find_joint_by_role(skeleton, lower_words, no_lower, left);
            arm.end     = find_joint_by_role(skeleton, hand_words, no_finger, left);
        }

        // the legs are the ones the foot ik already found
        if (!m_foot_ik_resolved)
        {
            ResolveFootIkJoints(skeleton);
        }
        LimbIk& leg_l = m_limb_ik[static_cast<size_t>(IkLimb::FootLeft)];
        LimbIk& leg_r = m_limb_ik[static_cast<size_t>(IkLimb::FootRight)];
        leg_l.upper   = m_foot_ik_l.thigh;
        leg_l.lower   = m_foot_ik_l.calf;
        leg_l.end     = m_foot_ik_l.foot;
        leg_r.upper   = m_foot_ik_r.thigh;
        leg_r.lower   = m_foot_ik_r.calf;
        leg_r.end     = m_foot_ik_r.foot;
    }

    // The solver only knows where the elbow is. An elbow is a hinge that folds towards the front of the upper arm and
    // nowhere else, so the shoulder turns until that front faces the fold, and the forearm takes half the wrist's turn.
    void Animator::RelaxArm(const Skeleton& skeleton, vector<Matrix>& local_matrices, const LimbIk& arm, const Vector3& pole)
    {
        const auto& bind = skeleton.bind_global_matrices;
        if (bind.size() != skeleton.joint_count)
        {
            return;
        }
        skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
        const Matrix& upper    = m_ik_globals[arm.upper];
        const Matrix& lower    = m_ik_globals[arm.lower];
        const Vector3 shoulder = upper.GetTranslation();
        const Vector3 elbow    = lower.GetTranslation();
        const Vector3 wrist    = m_ik_globals[arm.end].GetTranslation();
        const Vector3 along    = (elbow - shoulder).Normalized();
        const Vector3 onwards  = (wrist - elbow).Normalized();
        const Vector3 line     = (wrist - shoulder).Normalized();
        Vector3 fold           = shoulder - pole;
        fold                   = fold - line * fold.Dot(line);
        fold                   = fold - along * fold.Dot(along);
        if (fold.LengthSquared() < 1e-8f)
        {
            return;
        }
        fold.Normalize();
        const Vector3 fold_lower = fold * onwards.Dot(along) - along * onwards.Dot(fold);

        // in the t-pose both halves of the arm fold towards where he faces
        const Vector3 front(0.0f, 0.0f, -1.0f);
        const Quaternion upper_turn = Quaternion::FromLookRotation(along, fold) *
            Quaternion::FromLookRotation(bind[arm.lower].GetTranslation() - bind[arm.upper].GetTranslation(), front).Inverse();
        const Quaternion lower_turn = Quaternion::FromLookRotation(onwards, fold_lower) *
            Quaternion::FromLookRotation(bind[arm.end].GetTranslation() - bind[arm.lower].GetTranslation(), front).Inverse();

        const Quaternion hand = arm.rotation * (lower_turn * bind[arm.end].GetRotation()).Inverse();
        const float side      = hand.w < 0.0f ? -1.0f : 1.0f;
        const float turn      = 2.0f * atan2f(side * Vector3(hand.x, hand.y, hand.z).Dot(onwards), side * hand.w);
        const Quaternion roll = Quaternion::FromAxisAngle(onwards, clamp(turn, -1.6f, 1.6f) * 0.5f);

        const float amount = arm.relax * arm.weight;
        const Matrix new_upper(shoulder, Quaternion::Lerp(upper.GetRotation(), upper_turn * bind[arm.upper].GetRotation(), amount), upper.GetScale());
        const Matrix new_lower(elbow, Quaternion::Lerp(lower.GetRotation(), roll * lower_turn * bind[arm.lower].GetRotation(), amount), lower.GetScale());
        const int parent = skeleton.parent_indices[arm.upper];
        local_matrices[arm.upper] = parent < 0 ? new_upper : new_upper * m_ik_globals[parent].Inverted();
        local_matrices[arm.lower] = new_lower * new_upper.Inverted();
    }

    void Animator::ApplyLimbIk(const Skeleton& skeleton, vector<Matrix>& local_matrices)
    {
        bool any = false;
        for (const LimbIk& target : m_limb_ik)
        {
            any = any || target.weight > 0.001f;
        }
        if (!any || local_matrices.size() != skeleton.joint_count)
        {
            return;
        }

        if (!m_limb_ik_resolved)
        {
            ResolveLimbIkJoints(skeleton);
        }

        m_ik_globals.resize(skeleton.joint_count);
        // The seat and the driving clip both recline the torso. Pitch about the lumbar
        // joint just enough for the farther wrist to reach with a little elbow bend.
        if (m_grip_spine >= 0 && (m_grips[0].weight > 0.0f || m_grips[1].weight > 0.0f))
        {
            skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
            const Matrix& spine = m_ik_globals[m_grip_spine];
            float lean = 0.0f;
            float held = 0.0f; // what the hands that hold something ask for
            for (int i = 0; i < 2; ++i)
            {
                const LimbIk& arm = m_limb_ik[i];
                if (arm.upper < 0 || arm.lower < 0 || arm.end < 0 || arm.weight <= 0.0f)
                    continue;
                const Vector3 shoulder = m_ik_globals[arm.upper].GetTranslation();
                const Vector3 elbow = m_ik_globals[arm.lower].GetTranslation();
                const float reach = (shoulder - elbow).Length() + (elbow - m_ik_globals[arm.end].GetTranslation()).Length() - 0.032f;
                const Vector3 a = shoulder - spine.GetTranslation();
                const Vector3 b = arm.position - spine.GetTranslation();
                const float dot = a.y * b.y + a.z * b.z;
                const float cross = a.z * b.y - a.y * b.z;
                const float limit = dot + 0.5f * ((a - b).LengthSquared() - reach * reach);
                if (limit > dot && cross > 0.0f)
                {
                    const float angle = atan2f(cross, dot) - acosf(clamp(limit / sqrtf(dot*dot + cross*cross), -1.0f, 1.0f));
                    // A hand on its way to the dash gets there with the shoulder instead, see below.
                    const float asked = min(angle, 0.85f) * arm.weight;
                    const float busy  = m_gestures[i].weight;
                    lean = max(lean, min(asked, lerp(0.85f, 0.10f, busy)));
                    held = max(held, asked * (1.0f - busy));
                }
            }
            lean = max(lean, held);
            if (lean > 0.0f)
            {
                const int parent = skeleton.parent_indices[m_grip_spine];
                const Quaternion turn = Quaternion::FromAxisAngle(Vector3::Right, -lean);
                const Matrix bent(spine.GetTranslation(), turn * spine.GetRotation(), spine.GetScale());
                local_matrices[m_grip_spine] = parent < 0 ? bent : bent * m_ik_globals[parent].Inverted();
            }
        }

        // Reaching across a car turns the chest, brings the shoulder forward and leans the back a little. The rest comes
        // from the shoulder blade, more of a lean would put the collar in front of the driver's own eyes. The hips stay
        // in the seat, and it is only as far as the arm is short.
        for (int i = 0; i < 2; ++i)
        {
            const LimbIk& arm = m_limb_ik[i];
            if (m_gestures[i].weight <= 0.0f || arm.weight <= 0.0f || arm.upper < 0 || arm.lower < 0 || arm.end < 0)
                continue;
            const int clavicle = skeleton.parent_indices[arm.upper];
            const int chest    = clavicle < 0 ? -1 : skeleton.parent_indices[clavicle];
            const int joints[] = { chest, clavicle, m_grip_spine };
            const float most[] = { 0.45f, 0.42f, 0.12f };
            for (int j = 0; j < 3; ++j)
            {
                if (joints[j] < 0)
                    continue;
                skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
                const Vector3 shoulder = m_ik_globals[arm.upper].GetTranslation();
                const Vector3 elbow    = m_ik_globals[arm.lower].GetTranslation();
                const float reach      = (shoulder - elbow).Length() + (elbow - m_ik_globals[arm.end].GetTranslation()).Length() - 0.045f;
                const Matrix& joint    = m_ik_globals[joints[j]];
                const Vector3 a        = shoulder - joint.GetTranslation();
                const Vector3 b        = arm.position - joint.GetTranslation();
                Vector3 axis           = j == 0 ? Vector3::Up : Vector3::Cross(a, b);
                if (axis.LengthSquared() < 1e-8f)
                    continue;
                axis.Normalize();
                if ((Quaternion::FromAxisAngle(axis, 0.01f) * a - b).LengthSquared() > (Quaternion::FromAxisAngle(axis, -0.01f) * a - b).LengthSquared())
                    axis = -axis;
                float low = 0.0f, high = most[j];
                if ((a - b).LengthSquared() <= reach * reach)
                    continue;
                for (int n = 0; n < 12; ++n)
                {
                    const float middle = (low + high) * 0.5f;
                    ((Quaternion::FromAxisAngle(axis, middle) * a - b).LengthSquared() > reach * reach ? low : high) = middle;
                }
                const int parent = skeleton.parent_indices[joints[j]];
                const Matrix turned(joint.GetTranslation(), Quaternion::FromAxisAngle(axis, high * m_gestures[i].weight) * joint.GetRotation(), joint.GetScale());
                local_matrices[joints[j]] = parent < 0 ? turned : turned * m_ik_globals[parent].Inverted();
            }

            if (clavicle >= 0 && chest >= 0)
            {
                skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
                const Vector3 shoulder = m_ik_globals[arm.upper].GetTranslation();
                const Vector3 elbow    = m_ik_globals[arm.lower].GetTranslation();
                const float reach      = (shoulder - elbow).Length() + (elbow - m_ik_globals[arm.end].GetTranslation()).Length() - 0.012f;
                const Vector3 away     = arm.position - shoulder;
                const float distance   = away.Length();
                if (distance > reach)
                {
                    const Matrix& joint = m_ik_globals[clavicle];
                    const Vector3 slide = away * (min(distance - reach, 0.12f) * m_gestures[i].weight / distance);
                    const Matrix moved(joint.GetTranslation() + slide, joint.GetRotation(), joint.GetScale());
                    local_matrices[clavicle] = moved * m_ik_globals[chest].Inverted();
                }
            }
        }

        for (const LimbIk& target : m_limb_ik)
        {
            if (target.weight <= 0.001f || target.upper < 0 || target.lower < 0 || target.end < 0)
            {
                continue;
            }

            const uint32_t upper = static_cast<uint32_t>(target.upper);
            const uint32_t lower = static_cast<uint32_t>(target.lower);
            const uint32_t end   = static_cast<uint32_t>(target.end);

            // the limbs are separate chains, but a hand's parents can be another limb's joints on odd rigs, so each
            // solve reads the pose the one before it left
            skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);

            // the clip's own elbow or knee is the pole unless the script names one, so the limb bends the way it was animated
            Vector3 pole = target.has_pole ? target.pole : m_ik_globals[lower].GetTranslation();
            if (target.relax > 0.0f)
            {
                // the weight of the arm takes the elbow down, clear of the ribs
                const Vector3 shoulder = m_ik_globals[upper].GetTranslation();
                const float outwards   = skeleton.bind_global_matrices[upper].GetTranslation().x < 0.0f ? -0.45f : 0.45f;
                pole = Vector3::Lerp(pole, Vector3::Lerp(shoulder, target.position, 0.5f) + Vector3(outwards, -1.0f, 0.0f) * 0.25f, target.relax);
            }
            animation_ik::SolveTwoBone(skeleton, local_matrices, upper, lower, end, target.position, pole, target.weight);
            if (target.relax > 0.0f)
            {
                RelaxArm(skeleton, local_matrices, target, pole);
            }

            // the chain put the end joint in place, its rotation is the target's whatever the forearm or shin did
            skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
            const int16_t parent        = skeleton.parent_indices[end];
            const Matrix parent_global  = parent < 0 ? Matrix::Identity : m_ik_globals[static_cast<uint32_t>(parent)];
            const Quaternion rotation   = Quaternion::Lerp(m_ik_globals[end].GetRotation(), target.rotation, target.weight);
            const Matrix end_global     = Matrix(m_ik_globals[end].GetTranslation(), rotation, m_ik_globals[end].GetScale());
            local_matrices[end]         = end_global * parent_global.Inverted();
        }

        for (const HandGrip& grip : m_grips)
        {
            if (grip.weight <= 0.0f || grip.skeleton != &skeleton)
                continue;
            for (const HandGrip::Joint& joint : grip.joints)
            {
                if (joint.index < 0 || static_cast<size_t>(joint.index) >= local_matrices.size())
                    continue;
                Matrix& local = local_matrices[joint.index];
                const Quaternion open = skeleton.bind_local_matrices[joint.index].GetRotation();
                const Quaternion pose = Quaternion::Lerp(open, joint.closed, grip.closure);
                local = Matrix(local.GetTranslation(), Quaternion::Lerp(local.GetRotation(), pose, grip.weight), local.GetScale());
            }
        }

        for (const HandGesture& gesture : m_gestures)
        {
            if (gesture.weight <= 0.0f || gesture.skeleton != &skeleton)
                continue;
            for (const HandGrip::Joint& joint : gesture.joints)
            {
                if (joint.index < 0 || static_cast<size_t>(joint.index) >= local_matrices.size())
                    continue;
                Matrix& local = local_matrices[joint.index];
                local = Matrix(local.GetTranslation(), Quaternion::Lerp(local.GetRotation(), joint.closed, gesture.weight), local.GetScale());
            }
        }
    }

    void Animator::SetLookAtTarget(const Vector3& world_target, float weight)
    {
        m_look_at_target        = world_target;
        m_look_at_target_weight = clamp(weight, 0.0f, 1.0f);
    }

    void Animator::ClearLookAtTarget()
    {
        m_look_at_target_weight = 0.0f;
    }

    void Animator::SetEmotion(const string& emotion_name, float intensity)
    {
        string lower = emotion_name;
        for (char& ch : lower)
        {
            ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        }
        m_emotion_name      = lower.empty() ? "neutral" : lower;
        m_emotion_intensity = clamp(intensity, 0.0f, 1.5f);
    }

    void Animator::SetEmotionWeight(float intensity)
    {
        m_emotion_intensity = clamp(intensity, 0.0f, 1.5f);
    }

    Animator::FacialRigPose Animator::EvaluateEmotionPreset(const string& emotion_name, float intensity)
    {
        FacialRigPose p;
        const float w = clamp(intensity, 0.0f, 1.5f);
        if (w <= 0.0001f || emotion_name == "neutral")
        {
            return p;
        }

        if (emotion_name == "happy" || emotion_name == "smile")
        {
            p.brow_inner_l =  0.22f * w;
            p.brow_inner_r =  0.22f * w;
            p.brow_outer_l =  0.18f * w;
            p.brow_outer_r =  0.18f * w;
            p.eye_squint   =  0.46f * w; // warm Duchenne lower-lid crinkle + crow's feet
            p.cheek_raise  =  0.95f * w;
            p.smile_l      =  1.00f * w;
            p.smile_r      =  1.00f * w;
            p.jaw_open     =  0.24f * w; // subtle warm parted smile letting upper teeth catch light naturally
            p.head_tilt    =  0.035f * w;
            p.head_pitch   = -0.025f * w;
        }
        else if (emotion_name == "focused" || emotion_name == "intense")
        {
            p.brow_inner_l = -0.55f * w;
            p.brow_inner_r = -0.55f * w;
            p.brow_outer_l = -0.25f * w;
            p.brow_outer_r = -0.25f * w;
            p.brow_knit    =  0.55f * w;
            p.eye_squint   =  0.55f * w;
            p.lip_press    =  0.55f * w;
            p.head_pitch   =  0.045f * w;
        }
        else if (emotion_name == "surprised" || emotion_name == "surprise")
        {
            p.brow_inner_l =  1.05f * w;
            p.brow_inner_r =  1.05f * w;
            p.brow_outer_l =  0.85f * w;
            p.brow_outer_r =  0.85f * w;
            p.eye_widen    =  0.90f * w;
            p.jaw_open     =  0.95f * w;
            p.lip_round    =  0.42f * w;
            p.head_pitch   = -0.055f * w;
        }
        else if (emotion_name == "stern" || emotion_name == "angry")
        {
            p.brow_inner_l = -1.00f * w;
            p.brow_inner_r = -1.00f * w;
            p.brow_outer_l =  0.12f * w;
            p.brow_outer_r =  0.12f * w;
            p.brow_knit    =  0.95f * w;
            p.eye_squint   =  0.65f * w;
            p.smile_l      = -0.55f * w;
            p.smile_r      = -0.55f * w;
            p.lip_press    =  0.70f * w;
            p.nose_scrunch =  0.70f * w;
            p.head_pitch   =  0.065f * w;
        }
        else if (emotion_name == "skeptical" || emotion_name == "smirk")
        {
            p.brow_inner_l =  0.75f * w;
            p.brow_outer_l =  0.95f * w;
            p.brow_inner_r = -0.60f * w;
            p.brow_outer_r = -0.35f * w;
            p.brow_knit    =  0.25f * w;
            p.eye_squint   =  0.28f * w;
            p.cheek_raise  =  0.30f * w;
            p.smile_l      =  0.68f * w;
            p.smile_r      = -0.22f * w;
            p.head_tilt    = -0.075f * w;
            p.head_pitch   = -0.025f * w;
        }

        return p;
    }

    void Animator::ResolveLookAtJoints(const Skeleton& skeleton)
    {
        m_look_at_resolved = true;
        m_look_at_head_joint  = -1;
        m_look_at_neck_joint  = -1;
        m_look_at_spine_joint = -1;

        const char* head_candidates[]  = { "head", "Head", "mixamorig:Head" };
        const char* neck_candidates[]  = { "neck_01", "neck_02", "neck", "Neck", "mixamorig:Neck" };
        const char* spine_candidates[] = { "spine_03", "spine_02", "spine_01", "Spine2", "Spine1", "mixamorig:Spine2" };

        for (const char* c : head_candidates)
        {
            int32_t idx = FindJointIndex(skeleton, c);
            if (idx >= 0) { m_look_at_head_joint = idx; break; }
        }
        for (const char* c : neck_candidates)
        {
            int32_t idx = FindJointIndex(skeleton, c);
            if (idx >= 0) { m_look_at_neck_joint = idx; break; }
        }
        for (const char* c : spine_candidates)
        {
            int32_t idx = FindJointIndex(skeleton, c);
            if (idx >= 0) { m_look_at_spine_joint = idx; break; }
        }
    }

    void Animator::ApplyLookAt(const Skeleton& skeleton, vector<Matrix>& local_matrices, float delta_time)
    {
        if (local_matrices.size() != skeleton.joint_count)
        {
            return;
        }
        if (!m_look_at_resolved)
        {
            ResolveLookAtJoints(skeleton);
        }
        if (m_look_at_head_joint < 0)
        {
            return;
        }

        const float dt = clamp(delta_time > 0.0f ? delta_time : (1.0f / 60.0f), 0.001f, 0.05f);
        const float blend_alpha = 1.0f - expf(-dt * 6.5f);
        m_look_at_blend += (m_look_at_target_weight - m_look_at_blend) * blend_alpha;

        const FacialRigPose target_face = EvaluateEmotionPreset(m_emotion_name, m_emotion_intensity);
        const float tc = m_eye_state.clock;
        // Subtle organic resting head poise (gentle 2 deg editorial cant + slight relaxed chin lift + slow living micro-sway)
        // Breaks the rigid dead-level mannequin "Kubrick stare" while staying completely natural across all expressions.
        float desired_yaw   = sinf(tc * 0.34f + 0.5f) * 0.014f;
        float desired_pitch = target_face.head_pitch - 0.022f + sinf(tc * 0.46f) * 0.008f;
        float desired_roll  = target_face.head_tilt  + 0.036f + cosf(tc * 0.28f + 0.9f) * 0.010f;
        // Let larger glances recruit the neck after the eyes have acquired their target.
        // A fully weighted look-at remains under caller control.
        if (m_eye_state.valid)
        {
            const float follow = (1.0f - m_look_at_blend) * m_eye_state.gaze_move_t;
            desired_yaw   += follow * m_eye_state.gaze_yaw * 0.42f;
            desired_pitch += follow * m_eye_state.gaze_pitch * 0.32f;
            desired_roll  += follow * m_eye_state.gaze_yaw * 0.09f;
        }
        if (m_talking_enabled)
        {
            desired_pitch += sinf(tc * 2.4f) * 0.028f + sinf(tc * 4.7f + 0.8f) * 0.014f;
            desired_roll  += sinf(tc * 1.15f + 0.4f) * 0.032f;
            desired_yaw   += sinf(tc * 0.85f + 1.1f) * 0.035f;
        }

        const bool has_look_at = m_look_at_blend > 0.001f;
        // Use the authored head movement for the shared crowd walk. Adding
        // procedural resting sway here would force every walker to skin a
        // private mesh. An explicit glance still blends back into the clip.
        if (m_mesh && m_mesh->HasCrowdPoses() && m_loop && m_current_clip == "walk" &&
            !m_talking_enabled && !has_look_at && m_look_at_target_weight <= 0.001f &&
            (m_emotion_name == "neutral" || m_emotion_intensity <= 0.001f))
        {
            desired_yaw = desired_pitch = desired_roll = 0.0f;
        }
        const bool has_motion  = has_look_at || fabsf(desired_yaw) > 1e-4f || fabsf(desired_pitch) > 1e-4f || fabsf(desired_roll) > 1e-4f ||
            fabsf(m_look_at_head_yaw) > 1e-4f || fabsf(m_look_at_head_pitch) > 1e-4f || fabsf(m_look_at_head_roll) > 1e-4f;
        if (!has_motion)
        {
            return;
        }

        m_ik_globals.resize(skeleton.joint_count);
        skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);

        // Compute character-local head basis from bind eye basis transformed by the current un-rotated clip pose
        const Matrix head_skin      = skeleton.bind_inverse_global_matrices[m_look_at_head_joint] * m_ik_globals[m_look_at_head_joint];
        const Matrix head_rot_delta = m_ik_globals[m_look_at_head_joint] * skeleton.bind_inverse_global_matrices[m_look_at_head_joint];
        Vector3 head_fwd   = m_eye_state.valid ? (head_rot_delta.GetRotation() * m_eye_state.eye_forward) : Vector3::Forward;
        Vector3 head_up    = m_eye_state.valid ? (head_rot_delta.GetRotation() * m_eye_state.eye_up)      : Vector3::Up;
        Vector3 head_right = m_eye_state.valid ? (head_rot_delta.GetRotation() * m_eye_state.eye_right)   : -Vector3::Right;
        head_fwd   = head_fwd.Normalized();
        head_right = (head_right - head_fwd * Vector3::Dot(head_right, head_fwd)).Normalized();
        head_up    = (head_up - head_fwd * Vector3::Dot(head_up, head_fwd) - head_right * Vector3::Dot(head_up, head_right)).Normalized();

        if (has_look_at && GetEntity())
        {
            const Matrix world_to_model = GetEntity()->GetMatrix().Inverted();
            const Vector3 target_local  = m_look_at_target * world_to_model;
            const Vector3 eye_anchor    = m_eye_state.valid
                ? (((m_eye_state.eye_center_l + m_eye_state.eye_center_r) * 0.5f) * head_skin)
                : m_ik_globals[m_look_at_head_joint].GetTranslation();

            Vector3 to_target = target_local - eye_anchor;
            if (to_target.LengthSquared() > 1e-5f)
            {
                to_target = to_target.Normalized();
                const float tx = Vector3::Dot(to_target, head_right);
                const float ty = Vector3::Dot(to_target, head_up);
                const float tz = Vector3::Dot(to_target, head_fwd);

                // Smoothly release look-at if target goes far behind the character's head
                const float front_factor = clamp((tz + 0.15f) / 0.50f, 0.0f, 1.0f);
                const float raw_yaw   = atan2f(tx, max(tz, 0.18f));
                const float raw_pitch = atan2f(-ty, sqrtf(tx * tx + max(tz, 0.18f) * max(tz, 0.18f)));

                // Head follows ~72% of total gaze angle (eyes naturally take the lead and carry the rest!)
                desired_yaw   += clamp(raw_yaw * 0.72f, -0.66f, 0.66f) * m_look_at_blend * front_factor;
                desired_pitch += clamp(raw_pitch * 0.68f, -0.34f, 0.38f) * m_look_at_blend * front_factor;
                // Subtle natural head roll into side glances
                desired_roll  += clamp(desired_yaw * 0.12f, -0.07f, 0.07f);
            }
        }

        // Smooth inertial damping so eyes snap first and head + neck catch up organically
        const float head_alpha = 1.0f - expf(-dt * 6.0f);
        m_look_at_head_yaw   += (desired_yaw - m_look_at_head_yaw) * head_alpha;
        m_look_at_head_pitch += (desired_pitch - m_look_at_head_pitch) * head_alpha;
        m_look_at_head_roll  += (desired_roll - m_look_at_head_roll) * head_alpha;

        if (fabsf(m_look_at_head_yaw) < 1e-4f && fabsf(m_look_at_head_pitch) < 1e-4f && fabsf(m_look_at_head_roll) < 1e-4f)
        {
            return;
        }

        // Handedness-independent rotation axes: rotating head_fwd by +angle around Cross(a, b) moves a toward +b
        const Vector3 yaw_axis   = Vector3::Cross(head_fwd, head_right).Normalized();
        const Vector3 pitch_axis = Vector3::Cross(head_fwd, -head_up).Normalized();
        const Vector3 roll_axis  = head_fwd;

        auto rotate_joint = [&](int32_t joint_idx, float weight_yaw, float weight_pitch, float weight_roll)
        {
            if (joint_idx < 0 || joint_idx >= static_cast<int32_t>(skeleton.joint_count))
            {
                return;
            }
            skeleton.ComputeGlobalPose(local_matrices, m_ik_globals);
            const Quaternion q_yaw   = Quaternion::FromAxisAngle(yaw_axis, m_look_at_head_yaw * weight_yaw);
            const Quaternion q_pitch = Quaternion::FromAxisAngle(pitch_axis, m_look_at_head_pitch * weight_pitch);
            const Quaternion q_roll  = Quaternion::FromAxisAngle(roll_axis, m_look_at_head_roll * weight_roll);
            const Quaternion q_delta = (q_yaw * q_pitch * q_roll).Normalized();

            const Matrix& cur_global    = m_ik_globals[joint_idx];
            const Quaternion new_rot    = (q_delta * cur_global.GetRotation()).Normalized();
            const Matrix new_global     = Matrix(cur_global.GetTranslation(), new_rot, cur_global.GetScale());
            const int16_t parent        = skeleton.parent_indices[joint_idx];
            const Matrix parent_global  = parent < 0 ? Matrix::Identity : m_ik_globals[static_cast<uint32_t>(parent)];
            local_matrices[joint_idx]   = new_global * parent_global.Inverted();
        };

        // Distribute turn across upper spine -> neck -> head for natural posture
        if (m_look_at_spine_joint >= 0)
        {
            rotate_joint(m_look_at_spine_joint, 0.16f, 0.12f, 0.10f);
        }
        if (m_look_at_neck_joint >= 0)
        {
            rotate_joint(m_look_at_neck_joint, 0.34f, 0.33f, 0.30f);
        }
        rotate_joint(m_look_at_head_joint, 0.50f, 0.55f, 0.60f);
    }

    bool Animator::ResolveJointGlobal(const string& name, Matrix& out_global)
    {
        Mesh* mesh = ResolveMesh();
        const Skeleton* skeleton = mesh ? mesh->GetSkeleton().get() : nullptr;
        if (!skeleton)
        {
            return false;
        }

        const int32_t index = FindJointIndex(*skeleton, name);
        if (index < 0)
        {
            return false;
        }

        const vector<Matrix>& locals = m_last_local_matrices.size() == skeleton->joint_count ? m_last_local_matrices : skeleton->bind_local_matrices;
        if (locals.size() != skeleton->joint_count)
        {
            return false;
        }

        // walk up the parents, a script asks for a joint or two a frame and the whole pose is not worth computing for that
        Matrix global = locals[static_cast<uint32_t>(index)];
        for (int16_t parent = skeleton->parent_indices[static_cast<uint32_t>(index)]; parent >= 0; parent = skeleton->parent_indices[static_cast<uint32_t>(parent)])
        {
            global = global * locals[static_cast<uint32_t>(parent)];
        }
        out_global = global;
        return true;
    }

    Vector3 Animator::GetJointPosition(const string& name)
    {
        Matrix global;
        return ResolveJointGlobal(name, global) ? global.GetTranslation() : Vector3::Zero;
    }

    Quaternion Animator::GetJointRotation(const string& name)
    {
        Matrix global;
        return ResolveJointGlobal(name, global) ? global.GetRotation() : Quaternion::Identity;
    }

    bool Animator::AttachHand(Entity* hand, Entity* arm, HandAttach& out_attach)
    {
        if (!hand || !arm)
        {
            return false;
        }

        out_attach.hand = hand;
        out_attach.original_parent = hand->GetParent();
        out_attach.original_local.position = hand->GetPositionLocal();
        out_attach.original_local.rotation = hand->GetRotationLocal();
        out_attach.original_local.scale    = hand->GetScaleLocal();

        const Vector3 world_pos = hand->GetPosition();
        const Quaternion world_rot = hand->GetRotation();
        const Vector3 world_scale = hand->GetScale();

        hand->SetParent(arm);
        hand->SetPosition(world_pos);
        hand->SetRotation(world_rot);
        hand->SetScale(world_scale);
        out_attach.attached = true;
        return true;
    }

    void Animator::AttachHandsToArms()
    {
        if (m_hands_attached || m_hands_attach_attempted || !m_mesh || !m_mesh->GetSkeleton())
        {
            return;
        }

        m_hands_attach_attempted = true;

        const Skeleton& skeleton = *m_mesh->GetSkeleton();
        Entity* root = GetEntity();

        Entity* arm_l = FindJointByName(skeleton, "LowerArm.L");
        Entity* arm_r = FindJointByName(skeleton, "LowerArm.R");
        Entity* hand_l = root ? root->GetDescendantByName("Hand.L") : nullptr;
        Entity* hand_r = root ? root->GetDescendantByName("Hand.R") : nullptr;

        if (!hand_l && root)
        {
            hand_l = root->GetChildByName("Hand.L");
        }
        if (!hand_r && root)
        {
            hand_r = root->GetChildByName("Hand.R");
        }

        bool any = false;
        any |= AttachHand(hand_l, arm_l, m_hand_l);
        any |= AttachHand(hand_r, arm_r, m_hand_r);
        m_hands_attached = any;
    }

    void Animator::RestoreHands()
    {
        auto restore_one = [](HandAttach& attach)
        {
            if (!attach.attached || !attach.hand)
            {
                return;
            }

            attach.hand->SetParent(attach.original_parent);
            attach.hand->SetPositionLocal(attach.original_local.position);
            attach.hand->SetRotationLocal(attach.original_local.rotation);
            attach.hand->SetScaleLocal(attach.original_local.scale);
            attach = {};
        };

        restore_one(m_hand_l);
        restore_one(m_hand_r);
        m_hands_attached = false;
        m_hands_attach_attempted = false;
    }

    void Animator::SetBoneEntitiesEnabled(bool enabled)
    {
        if (m_bone_entities_enabled == enabled)
        {
            return;
        }

        m_bone_entities_enabled = enabled;

        if (enabled)
        {
            // resolve lazily on the next tick
            m_joints_resolve_attempted = false;
            m_hands_attach_attempted   = false;
            return;
        }

        RestoreHands();
        RestoreBindEntityPoses();
        m_joint_entities.clear();
        m_bind_entity_poses.clear();
        m_joints_resolved = false;

        // mark both as done so nothing retries the lookups every frame
        m_joints_resolve_attempted = true;
        m_hands_attach_attempted   = true;
    }

    void Animator::ResolveJointEntities(const Skeleton& skeleton)
    {
        if (!m_bone_entities_enabled)
        {
            m_joints_resolved          = false;
            m_joints_resolve_attempted = true;
            m_hands_attach_attempted   = true;
            return;
        }

        m_joint_entities.assign(skeleton.joint_count, nullptr);
        m_bind_entity_poses.assign(skeleton.joint_count, {});

        Entity* root = GetEntity();

        if (!root || skeleton.joint_names.size() != skeleton.joint_count)
        {
            m_joints_resolved = false;
            return;
        }

        uint32_t resolved = 0;
        for (uint32_t i = 0; i < skeleton.joint_count; ++i)
        {
            const string& name = skeleton.joint_names[i];
            const int16_t parent_index = skeleton.parent_indices[i];

            Entity* entity = nullptr;
            if (parent_index < 0)
            {
                // root joint maps to mesh root (often renamed in lua)
                if (name == "RootNode" || name == root->GetObjectName())
                {
                    entity = root;
                }
                else
                {
                    entity = FindJointEntity(root, name);
                }
            }
            else
            {
                Entity* parent_entity = m_joint_entities[static_cast<uint32_t>(parent_index)];
                if (parent_entity)
                {
                    entity = FindJointEntity(parent_entity, name);
                }
            }

            m_joint_entities[i] = entity;
            if (entity)
            {
                m_bind_entity_poses[i].position = entity->GetPositionLocal();
                m_bind_entity_poses[i].rotation = entity->GetRotationLocal();
                m_bind_entity_poses[i].scale    = entity->GetScaleLocal();
                ++resolved;
            }
        }

        // skinned-only models may have 0 bone entities, still mark attempted
        m_joints_resolve_attempted = true;
        m_joints_resolved = resolved > 0;

        if (m_joints_resolved)
        {
            AttachHandsToArms();
        }
        else
        {
            m_hands_attach_attempted = true;
        }
    }

    void Animator::RestoreBindEntityPoses()
    {
        const uint32_t count = static_cast<uint32_t>(min(m_joint_entities.size(), m_bind_entity_poses.size()));
        for (uint32_t i = 0; i < count; ++i)
        {
            Entity* entity = m_joint_entities[i];
            if (!entity)
            {
                continue;
            }

            entity->SetPositionLocal(m_bind_entity_poses[i].position);
            entity->SetRotationLocal(m_bind_entity_poses[i].rotation);
            entity->SetScaleLocal(m_bind_entity_poses[i].scale);
        }
    }

    void Animator::EnsureDynamicBlas(Mesh* mesh)
    {
        if (m_dynamic_blas_ready || !mesh)
        {
            return;
        }

        // rebuild blas with allow_update so refit can track skinned verts (same as cloth)
        vector<Entity*> nodes;
        nodes.push_back(GetEntity());
        GetEntity()->GetDescendants(&nodes);

        uint32_t count    = 0;
        uint32_t excluded = 0;
        for (Entity* node : nodes)
        {
            if (!node)
            {
                continue;
            }

            Render* render = node->GetComponent<Render>();
            if (!render || render->GetMesh() != mesh)
            {
                continue;
            }

            if (render->HasFlag(RenderFlags::ExcludeFromRayTracing))
            {
                excluded++;
                continue;
            }

            render->SetAllowBlasUpdate(true);
            render->InvalidateAccelerationStructure();
            ++count;
        }

        if (count == 0)
        {
            if (excluded > 0)
            {
                m_dynamic_blas_ready = true;
            }
            return;
        }

        m_dynamic_blas_ready = true;
    }

    void Animator::MarkBlasNeedsRefit(Mesh* mesh)
    {
        if (!mesh)
        {
            return;
        }

        const auto* binding = mesh->GetSkeletalMeshBinding();
        for (Render* render : ResolveSkinRenders(mesh))
        {
            if (render->HasFlag(RenderFlags::ExcludeFromRayTracing)) continue;

            const uint32_t index = render->GetSubMeshIndex();
            const Matrix* pose = nullptr;
            if (binding && index < mesh->GetSubMeshCount() && mesh->GetRenderVertexOffset() == mesh->GetGlobalVertexOffset() &&
                binding->GetSections().size() == m_last_skinned_sections.size())
            {
                // A material can share vertices with another section. Preserve any pending refit
                // when none of this frame's published ranges touched the mapped BLAS.
                const auto& sections = binding->GetSections();
                const GeometryRange range = mesh->GetBlasRange(index);
                const uint64_t start = range.vertex_offset;
                const uint64_t end = start + range.vertex_count;
                const auto overlaps_range = [&](uint32_t offset, uint32_t count)
                {
                    const uint64_t first = uint64_t(mesh->GetGlobalVertexOffset()) + offset;
                    return count && first < end && start < first + count;
                };
                size_t match = sections.size();
                uint32_t overlaps = 0;
                bool changed = false;
                for (size_t s = 0; s < sections.size(); ++s)
                {
                    const auto& section = sections[s];
                    if (!overlaps_range(section.vertex_input_offset, section.vertex_count)) continue;
                    ++overlaps;
                    changed |= m_last_skinned_sections[s] != 0;
                    if (section.sub_mesh_index == index && section.vertex_count == range.vertex_count &&
                        uint64_t(mesh->GetGlobalVertexOffset()) + section.vertex_input_offset == start && section.IsValid())
                        match = s;
                }
                if (match < sections.size() && !changed) continue;

                // Cloth and procedural face/hair motion can move vertices after palette skinning.
                if (overlaps == 1 && match < sections.size() && match < m_skin_bind_cache.size() &&
                    m_skin_bind_cache[match].rigid_bone != UINT32_MAX && !render->HasInstancing() && !m_procedural_eyes_enabled)
                {
                    const bool cloth = m_cloth_enabled && any_of(m_cloth_state.surfaces.begin(), m_cloth_state.surfaces.end(),
                        [&](const ClothSurface& surface) { return overlaps_range(surface.vertex_offset, surface.vertex_count); });
                    if (!cloth) pose = &m_skin_bind_cache[match].rigid_pose;
                }
            }
            if (!mesh->SetRigidBlasPose(index, pose))
                render->SetNeedsBlasRefit(true);
        }
    }

    void Animator::FinalizePlacement()
    {
        PublishPoseBounds(m_mesh);
        StepStrandHair();
    }

    void Animator::PublishPoseBounds(Mesh* mesh)
    {
        if (!mesh || m_global_matrices.empty())
        {
            return;
        }

        // a skinned mesh is culled by a box, and the box of its bind pose does not hold a pose that sits, reaches or lies down,
        // so the box follows the joints: a seated driver's arms and legs stay drawn when the standing box falls behind the camera
        const Matrix model_to_world = GetEntity()->GetMatrix();
        Vector3 box_min = Vector3::Infinity;
        Vector3 box_max = Vector3::InfinityNeg;
        for (const Matrix& global : m_global_matrices)
        {
            const Vector3 joint = model_to_world * global.GetTranslation();
            box_min = Vector3::Min(box_min, joint);
            box_max = Vector3::Max(box_max, joint);
        }
        if (!box_min.IsFinite() || !box_max.IsFinite())
        {
            return;
        }

        // the flesh around the outermost joints: a skull over the head joint, a palm past the wrist, a toe past the ball
        const Vector3 scale  = GetEntity()->GetScale().Abs();
        const Vector3 margin = Vector3(0.3f * max(scale.x, max(scale.y, scale.z)));
        const BoundingBox box(box_min - margin, box_max + margin);
        for (Render* render : ResolveSkinRenders(mesh))
        {
            render->SetBoundingBoxOverride(box);
        }
    }

    const vector<Render*>& Animator::ResolveSkinRenders(Mesh* mesh)
    {
        m_skin_renders.clear();
        bool valid = m_skin_renders_mesh == mesh && !m_skin_render_ids.empty();
        for (uint64_t id : m_skin_render_ids)
        {
            if (!valid)
            {
                break;
            }
            Entity* entity = World::GetEntityById(id);
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            valid = render && render->GetMesh() == mesh;
            if (valid)
            {
                m_skin_renders.push_back(render);
            }
        }
        if (valid)
        {
            return m_skin_renders;
        }

        // the hierarchy walk allocates and visits every joint, so it only runs when the binding changes
        m_skin_renders.clear();
        m_skin_render_ids.clear();
        m_skin_renders_mesh = mesh;
        vector<Entity*> nodes;
        nodes.push_back(GetEntity());
        GetEntity()->GetDescendants(&nodes);
        for (Entity* node : nodes)
        {
            Render* render = node ? node->GetComponent<Render>() : nullptr;
            if (render && render->GetMesh() == mesh)
            {
                m_skin_renders.push_back(render);
                m_skin_render_ids.push_back(node->GetObjectId());
            }
        }
        return m_skin_renders;
    }

    void Animator::UpdateActiveSections(Mesh* mesh, const SkeletalMeshBinding& binding)
    {
        const auto& sections = binding.GetSections();
        const vector<Render*>& renders = ResolveSkinRenders(mesh);
        if (renders.empty())
        {
            m_active_sections.assign(sections.size(), 1u);
            m_eyes_active = true;
            return;
        }

        auto pose_changed_enough = [](const vector<Matrix>& current, const vector<Matrix>& previous, float threshold) -> bool
        {
            if (current.size() != previous.size())
            {
                return true;
            }
            for (size_t i = 0; i < current.size(); ++i)
            {
                const float* a = &current[i].m00;
                const float* b = &previous[i].m00;
                for (int k = 0; k < 16; ++k)
                {
                    if (abs(a[k] - b[k]) >= threshold)
                    {
                        return true;
                    }
                }
            }
            return false;
        };

        m_active_sections.assign(sections.size(), 0u);
        // Sections only used by ExcludeFromPrimaryCamera renders (e.g. first-person head and hair) still show in traced
        // reflections, next to clothes that move every frame. An older pose there shakes the head and pushes skin through
        // the shirt. Without traced reflections they only cast shadows, 1/4 rate is enough once the pose moved.
        const uint32_t phase = static_cast<uint32_t>(GetEntity()->GetObjectId() % 16);
        const bool seen_in_reflections = RHI_Device::Caps().ray_tracing &&
            (cvar_ray_traced_reflections.GetValue() != 0.0f || cvar_restir_pt.GetValueAs<bool>());
        const bool update_excluded_sections = !m_skin_published || seen_in_reflections ||
            (((skinning_frame + phase) % 4 == 0) && pose_changed_enough(m_global_matrices, m_last_excluded_global_matrices, 0.003f));
        m_excluded_sections_due = update_excluded_sections;
        for (Render* render : renders)
        {
            if (!render || !render->GetEntity() || !render->GetEntity()->IsActive())
            {
                continue;
            }
            const bool excluded = render->HasFlag(RenderFlags::ExcludeFromPrimaryCamera);
            if (excluded && !update_excluded_sections)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            for (size_t s = 0; s < sections.size(); ++s)
            {
                if (sections[s].sub_mesh_index == sub_idx)
                {
                    m_active_sections[s] = 1u;
                }
            }
        }

        m_eyes_active = false;
        if (m_eye_state.valid)
        {
            auto vertex_in_active_section = [&](uint32_t vertex_index) -> bool
            {
                for (size_t s = 0; s < sections.size(); ++s)
                {
                    if (!m_active_sections[s])
                    {
                        continue;
                    }
                    const SkeletalMeshSection& sec = sections[s];
                    if (vertex_index >= sec.vertex_input_offset && vertex_index < sec.vertex_input_offset + sec.vertex_count)
                    {
                        return true;
                    }
                }
                return false;
            };
            if (!m_eye_state.left_eye_vertices.empty() && vertex_in_active_section(m_eye_state.left_eye_vertices[0]))
            {
                m_eyes_active = true;
            }
            else if (!m_eye_state.eyelid_vertices.empty() && vertex_in_active_section(m_eye_state.eyelid_vertices[0].vertex_index))
            {
                m_eyes_active = true;
            }
        }
    }

    bool Animator::IsSubMeshActive(const SkeletalMeshBinding& binding, uint32_t sub_mesh_index) const
    {
        const auto& sections = binding.GetSections();
        if (m_active_sections.size() != sections.size())
        {
            return true;
        }
        for (size_t s = 0; s < sections.size(); ++s)
        {
            if (sections[s].sub_mesh_index == sub_mesh_index)
            {
                return m_active_sections[s] != 0u;
            }
        }
        return true;
    }

    bool Animator::IsSkinDue(Mesh* mesh)
    {
        // The first pose always publishes. Afterwards distant and off-screen characters
        // skin at a reduced rate; off-screen ones still refresh their shadow and reflection
        // shapes. The per-entity phase spreads the reduced-rate work across frames.
        // The cinematic camera can cut straight to the player after a seat or
        // location change. Publish the pose while the actor is still offscreen.
        if (!m_skin_published || m_skin_renders_mesh != mesh ||
            (m_late_placement && World::GetActiveCameraOverride()))
        {
            return true;
        }

        bool any_active = false;
        bool visible = false;
        float distance_squared = numeric_limits<float>::max();
        const vector<Render*>& renders = ResolveSkinRenders(mesh);
        if (renders.empty())
        {
            any_active = true;
        }
        for (Render* render : renders)
        {
            if (!render || !render->GetEntity() || !render->GetEntity()->IsActive())
            {
                continue;
            }
            any_active = true;
            if (!render->HasFlag(RenderFlags::ExcludeFromPrimaryCamera))
            {
                visible = visible || render->IsVisible();
            }
        }
        if (!any_active)
        {
            return false;
        }
        if (Camera* camera = World::GetCamera())
        {
            distance_squared = Vector3::DistanceSquared(camera->GetEntity()->GetPosition(), GetEntity()->GetPosition());
        }

        uint32_t interval = 1;
        // For a late-placed body the camera has moved, but the last pose box is
        // still at the previous seat. It cannot decide whether to skip nearby IK.
        if (!visible && !m_late_placement)
        {
            // Skip CPU skinning completely for offscreen characters past 10 m once their initial pose is published.
            if (distance_squared > 10.0f * 10.0f)
            {
                return false;
            }
            interval = 16;
        }
        else if (distance_squared > 55.0f * 55.0f)
        {
            interval = 8;
        }
        else if (distance_squared > 25.0f * 25.0f)
        {
            interval = 4;
        }
        else if (distance_squared > 10.0f * 10.0f)
        {
            interval = 2;
        }
        if (m_min_skin_interval > interval)
        {
            interval = m_min_skin_interval;
        }
        const uint32_t phase = static_cast<uint32_t>(GetEntity()->GetObjectId() % 16);
        return (skinning_frame + phase) % interval == 0;
    }

    void Animator::ApplyHierarchy(
        const Skeleton& skeleton,
        const vector<Matrix>& local_matrices
    )
    {
        if (!m_joints_resolved || local_matrices.size() != skeleton.joint_count)
        {
            return;
        }

        Entity* root = GetEntity();

        for (uint32_t i = 0; i < skeleton.joint_count; ++i)
        {
            Entity* entity = m_joint_entities[i];
            if (!entity)
            {
                continue;
            }

            // never overwrite the instance root (lua/ai sets world pos/scale there)
            if (entity == root)
            {
                continue;
            }

            const Matrix& local = local_matrices[i];
            Vector3 scale = local.GetScale();
            if (fabsf(scale.x) < 1.0e-6f || fabsf(scale.y) < 1.0e-6f || fabsf(scale.z) < 1.0e-6f)
            {
                scale = Vector3::One;
            }

            entity->SetTransformLocalDeferred(local.GetTranslation(), local.GetRotation(), scale);
        }
        // Each joint setter used to propagate through all descendants, repeatedly
        // recomputing the same bones. Publish the complete pose in one traversal.
        root->UpdateTransform();
    }

    void Animator::CaptureBindPose()
    {
        m_skin_bind_cache.clear();
        Mesh* mesh = ResolveMesh();
        if (!mesh)
        {
            m_bind_captured = false;
            return;
        }

        m_bind_vertices = mesh->GetVertices();
        m_skinned_vertices = m_bind_vertices;
        m_last_skinned_sections.clear();
        m_bind_captured = !m_bind_vertices.empty();

        if (mesh->GetSkeleton())
        {
            ResolveJointEntities(*mesh->GetSkeleton());
        }
    }

    bool Animator::Play(const string& clip_name)
    {
        return PlayAtPhase(clip_name, 0.0f);
    }

    bool Animator::PlayAtPhase(const string& clip_name, float phase)
    {
        Mesh* mesh = ResolveMesh();
        if (!mesh)
        {
            SP_LOG_WARNING("Animator::Play: no animated mesh with clips on '%s'", GetEntity()->GetObjectName().c_str());
            return false;
        }

        if (!m_bind_captured)
        {
            CaptureBindPose();
        }

        if (!m_joints_resolve_attempted && mesh->GetSkeleton())
        {
            ResolveJointEntities(*mesh->GetSkeleton());
        }

        const vector<AnimationClip>& clips = mesh->GetAnimationClips();
        int32_t found = -1;
        for (uint32_t i = 0; i < static_cast<uint32_t>(clips.size()); ++i)
        {
            if (clips[i].name == clip_name)
            {
                found = static_cast<int32_t>(i);
                break;
            }
        }

        if (found < 0)
        {
            string needle = clip_name;
            transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
            for (uint32_t i = 0; i < static_cast<uint32_t>(clips.size()); ++i)
            {
                string hay = clips[i].name;
                transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
                if (hay.find(needle) != string::npos || needle.find(hay) != string::npos)
                {
                    found = static_cast<int32_t>(i);
                    break;
                }
            }
        }

        if (found < 0)
        {
            SP_LOG_WARNING("Animator::Play: clip '%s' not found (%u clips)", clip_name.c_str(), mesh->GetAnimationClipCount());
            return false;
        }

        // build the lookup here, play is main thread only so sampling never has to write to the clip
        animation_evaluate::EnsureSampleIndex(clips[found]);

        if (m_clip_index != found || m_current_clip != clips[found].name)
        {
            // Sample the actual incoming stride here. Seeking after Play would blend from the wrong foot.
            const float start_time = clamp(phase, 0.0f, 1.0f) * clips[found].duration_seconds;
            // inertialize out of whatever is on screen: a running clip, a held one shot, the bind
            // pose, or a transition still in flight. the source is a pose, so none of those need a
            // case of their own
            const shared_ptr<Skeleton>& skeleton = mesh->GetSkeleton();
            const float dt = static_cast<float>(Timer::GetDeltaTimeSec());
            const float dt_clamped = dt > 1.0e-5f ? dt : 0.016f;

            bool transitioned = false;
            if (skeleton && m_blend_duration > 0.0f && !m_anim_pose.empty())
            {
                vector<Matrix> dst;
                vector<Matrix> dst_next;

                // m_loop already describes the incoming clip, the caller sets it before Play
                if (animation_evaluate::SampleLocals(
                        clips[found], *skeleton, start_time, dst, m_loop) &&
                    animation_evaluate::SampleLocals(
                        clips[found], *skeleton, start_time + dt_clamped * m_speed, dst_next, m_loop))
                {
                    m_inertializer.Transition(
                        m_anim_pose,
                        m_anim_pose_previous,
                        dst,
                        dst_next,
                        dt_clamped
                    );
                    transitioned = true;
                }
            }

            if (!transitioned)
            {
                m_inertializer.Reset();
            }

            m_clip_index   = found;
            m_current_clip = clips[found].name;
            m_time         = start_time;
        }

        ClearExternalPose();
        m_playing           = true;
        m_edit_pose_applied = false;
        if (!Engine::IsFlagSet(EngineMode::Playing))
        {
            m_initial_clip = m_current_clip;
        }
        EnsureDynamicBlas(mesh);

        if (m_joints_resolved && !m_hands_attached)
        {
            AttachHandsToArms();
        }

        return true;
    }

    void Animator::Stop()
    {
        RestoreHands();
        ClearExternalPose();
        m_inertializer.Reset();
        m_anim_pose_previous.clear();
        m_playing           = false;
        m_edit_pose_applied = false;
        m_time              = 0.0f;
        m_clip_index      = -1;
        m_current_clip.clear();
        m_foot_ik_blend   = 0.0f;
        m_foot_ik_pelvis_offset = 0.0f;
        m_foot_ik_root_previous_valid = false;
        m_foot_ik_has_support = false;
        m_foot_ik_l.has_smooth = false;
        m_foot_ik_r.has_smooth = false;
        m_foot_ik_l.smooth_plant = 0.0f;
        m_foot_ik_r.smooth_plant = 0.0f;
        if (!m_initial_clip.empty())
        {
            Play(m_initial_clip);
            return;
        }
        m_strand_hair.Destroy();
        // bind pose after clearing clip state
        ApplyBindPose();
    }

    void Animator::ApplyBindPose()
    {
        Mesh* mesh = ResolveMesh();
        if (!mesh || !mesh->GetSkeleton())
        {
            RestoreBindEntityPoses();
            return;
        }

        if (!m_bind_captured)
        {
            CaptureBindPose();
        }

        const shared_ptr<Skeleton>& skeleton = mesh->GetSkeleton();
        if (!skeleton || skeleton->bind_local_matrices.empty())
        {
            RestoreBindEntityPoses();
            return;
        }

        RestoreBindEntityPoses();
        if (m_skin_inactive_bind_pose || !GetEntity() || GetEntity()->GetActive())
        {
            SkinFromLocalPose(mesh, *skeleton, skeleton->bind_local_matrices);
        }
        else
        {
            // A hidden runtime rig will always start a new clip before it is
            // drawn again. Reset its pose and cloth without uploading vertices.
            m_global_matrices = skeleton->bind_global_matrices;
            m_skin_published = false;
            m_cloth_state.has_prev_world = false;
            for (auto& surface : m_cloth_state.surfaces) surface.settled = false;
        }
        // keep bind as the transition source, a later Play eases out of it instead of cutting
        m_last_local_matrices = skeleton->bind_local_matrices;
        m_anim_pose = skeleton->bind_local_matrices;
        m_anim_pose_previous.clear();
    }

    void Animator::Pause()
    {
        if (!m_external_pose_active)
        {
            m_playing = false;
        }
    }

    void Animator::Resume()
    {
        if (m_external_pose_active)
        {
            return;
        }

        if (m_clip_index >= 0)
        {
            m_playing = true;
        }
    }

    const Skeleton* Animator::GetSkeleton() const
    {
        Mesh* mesh = const_cast<Animator*>(this)->ResolveMesh();
        if (!mesh)
        {
            return nullptr;
        }

        return mesh->GetSkeleton().get();
    }

    void Animator::SetExternalPose(const vector<Matrix>& local_pose)
    {
        m_external_local_matrices = local_pose;
        m_last_local_matrices = local_pose;
        // ragdoll owns the pose now, a later Play eases out of wherever the body ended up
        m_anim_pose = local_pose;
        m_anim_pose_previous.clear();
        m_inertializer.Reset();
        m_external_pose_active = !m_external_local_matrices.empty();
        if (m_external_pose_active)
        {
            m_playing = false;
            m_foot_ik_enabled = false;
        }
    }

    void Animator::ClearExternalPose()
    {
        m_external_pose_active = false;
        m_external_local_matrices.clear();
    }

    void Animator::SkinFromLocalPose(
        Mesh* mesh,
        const Skeleton& skeleton,
        const vector<Matrix>& local_matrices,
        bool sample_clip
    )
    {
        if (!mesh || local_matrices.size() != skeleton.joint_count)
        {
            return;
        }

        if (!m_joints_resolve_attempted)
        {
            ResolveJointEntities(skeleton);
        }

        SP_PROFILE_CPU_START("animation_hierarchy");
        ApplyHierarchy(skeleton, local_matrices);
        SP_PROFILE_CPU_END();

        SkeletalMeshBinding* binding = mesh->GetSkeletalMeshBinding();
        if (!binding || !m_bind_captured || m_bind_vertices.empty())
        {
            return;
        }

        m_global_matrices.resize(local_matrices.size());
        skeleton.ComputeGlobalPose(
            local_matrices,
            m_global_matrices
        );

        if (mesh->HasCrowdPoses() && sample_clip)
        {
            const auto& renders = ResolveSkinRenders(mesh);
            sample_clip = all_of(renders.begin(), renders.end(), [](const Render* render)
            {
                return render->HasFlag(RenderFlags::ExcludeFromRayTracing);
            });
        }
        if (mesh->SelectCrowdPose(sample_clip ? m_clip_index : -1, m_time))
        {
            m_skin_published = true;
            PublishPoseBounds(mesh);
            return;
        }
        EnsureDynamicBlas(mesh);

        if (GetEntity())
        {
            m_cached_world_matrix = GetEntity()->GetMatrix();
        }
        if (m_cloth_enabled)
        {
            ResolveSkinnedCloth(mesh, skeleton);
            if (!m_cloth_state.surfaces.empty() && GetEntity())
            {
                m_cloth_state.cached_world = m_cached_world_matrix;
            }
        }
        if (m_procedural_eyes_enabled)
        {
            ResolveProceduralEyes(mesh, skeleton);
        }

        UpdateActiveSections(mesh, *binding);

        // per-section dirty bone filtering: skip skinning and GPU uploading any mesh section
        // whose influencing bones did not move since that section was last published (e.g.
        // 97k-vertex hair, shoes, or legs while only the arms steer)
        const auto& sections = binding->GetSections();
        const bool has_active_cloth = m_cloth_enabled && !m_cloth_state.surfaces.empty();
        if (m_section_bones_mesh != mesh || m_section_used_bones.size() != sections.size())
        {
            m_section_bones_mesh = mesh;
            m_section_used_bones.assign(sections.size(), {});
            m_section_last_matrices.assign(sections.size(), {});
            m_section_published.assign(sections.size(), 0u);
            vector<uint8_t> seen(m_global_matrices.size(), 0u);
            for (size_t s = 0; s < sections.size(); ++s)
            {
                fill(seen.begin(), seen.end(), 0u);
                auto& used = m_section_used_bones[s];
                for (const SkeletalVertexInfluence& inf : sections[s].influences)
                {
                    for (uint32_t w = 0; w < 4; ++w)
                    {
                        if (inf.bone_weights[w] > 0.0f)
                        {
                            const uint16_t b = inf.bone_indices[w];
                            if (b < seen.size() && !seen[b])
                            {
                                seen[b] = 1u;
                                used.push_back(b);
                            }
                        }
                    }
                }
            }
        }
        if (!m_skin_published || m_last_skinned_mesh != mesh)
        {
            m_section_published.assign(sections.size(), 0u);
        }

        if (m_skin_published && m_last_skinned_mesh == mesh &&
            m_active_sections.size() == sections.size())
        {
            constexpr float pose_threshold = 0.0015f;
            const bool animate_face = m_procedural_eyes_enabled && m_eyes_active &&
                m_eye_state.valid && m_eye_state.built_mesh == mesh;
            bool any_section_active = false;
            for (size_t s = 0; s < sections.size(); ++s)
            {
                if (!m_active_sections[s])
                {
                    continue;
                }
                // Cloth needs a fresh reference pose even when its bones are stationary.
                if (has_active_cloth && any_of(m_cloth_state.surfaces.begin(), m_cloth_state.surfaces.end(),
                    [&](const ClothSurface& surface) { return surface.sub_mesh_index == sections[s].sub_mesh_index; }))
                {
                    any_section_active = true;
                    continue;
                }
                if (m_section_published[s] && !m_section_used_bones[s].empty() &&
                    m_section_last_matrices[s].size() == m_section_used_bones[s].size())
                {
                    bool section_moved = false;
                    const auto& used = m_section_used_bones[s];
                    const auto& prev = m_section_last_matrices[s];
                    for (size_t k = 0; k < used.size() && !section_moved; ++k)
                    {
                        const uint16_t b = used[k];
                        // Blinks and expressions deform vertices after skinning. Give the face
                        // a fresh base and publish it even when the head bone barely moves.
                        if (animate_face && b == m_eye_state.head_joint)
                        {
                            section_moved = true;
                            break;
                        }
                        if (b >= m_global_matrices.size())
                        {
                            continue;
                        }
                        const float* a = &m_global_matrices[b].m00;
                        const float* p = &prev[k].m00;
                        for (int c = 0; c < 16; ++c)
                        {
                            if (abs(a[c] - p[c]) >= pose_threshold)
                            {
                                section_moved = true;
                                break;
                            }
                        }
                    }
                    if (!section_moved)
                    {
                        m_active_sections[s] = 0u;
                        continue;
                    }
                }
                any_section_active = true;
            }
            if (!any_section_active)
            {
                return;
            }
        }

        if (m_active_sections.size() == sections.size())
        {
            for (size_t s = 0; s < sections.size(); ++s)
            {
                if (!m_active_sections[s])
                {
                    continue;
                }
                const auto& used = m_section_used_bones[s];
                auto& prev = m_section_last_matrices[s];
                prev.resize(used.size());
                for (size_t k = 0; k < used.size(); ++k)
                {
                    const uint16_t b = used[k];
                    prev[k] = b < m_global_matrices.size() ? m_global_matrices[b] : Matrix::Identity;
                }
                m_section_published[s] = 1u;
            }
        }
        if (m_excluded_sections_due)
        {
            m_last_excluded_global_matrices = m_global_matrices;
        }

        if (batch_skinning)
        {
            // A script may replace the pose again this frame; only publish its final pose.
            for (SkinningJob& job : skinning_jobs)
            {
                if (job.animator == this)
                {
                    job.mesh = static_pointer_cast<Mesh>(mesh->shared_from_this());
                    return;
                }
            }
            skinning_jobs.push_back({this, static_pointer_cast<Mesh>(mesh->shared_from_this()), false});
            return;
        }
        SP_PROFILE_CPU_START("animation_skin");
        RestoreSkippedSections(mesh, *binding);
        if (animation_evaluate::SkinMesh(
            *binding,
            m_global_matrices,
            skeleton.bind_inverse_global_matrices,
            m_bind_vertices,
            m_skinned_vertices,
            m_skin_matrices,
            m_active_sections.empty() ? nullptr : &m_active_sections, &m_skin_bind_cache))
        {
            StepSkinnedCloth(mesh, skeleton, m_cloth_dt);
            StepProceduralEyes(mesh, skeleton, m_cloth_dt);
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("animation_upload");
            PublishSkinnedVertices(mesh);
        }
        SP_PROFILE_CPU_END();
    }

    void Animator::ResetSkinnedCloth()
    {
        m_cloth_state = {};
    }

    void Animator::ResolveSkinnedCloth(Mesh* mesh, const Skeleton& skeleton)
    {
        if (!mesh || m_cloth_state.built_mesh == mesh)
        {
            return;
        }

        m_cloth_state = {};
        m_cloth_state.built_mesh = mesh;

        auto to_lower = [](string value)
        {
            for (char& ch : value)
            {
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            }
            return value;
        };

        auto is_cloth_garment = [&](const string& entity_name, const string& mat_name) -> bool
        {
            const string combined = to_lower(entity_name + " " + mat_name);
            if (combined.find("skin") != string::npos || combined.find("face") != string::npos ||
                combined.find("hair") != string::npos || combined.find("eye") != string::npos ||
                combined.find("lash") != string::npos || combined.find("brow") != string::npos ||
                combined.find("beard") != string::npos || combined.find("shoe") != string::npos ||
                combined.find("boot") != string::npos || combined.find("pant") != string::npos ||
                combined.find("jean") != string::npos || combined.find("trouser") != string::npos ||
                combined.find("caruncle") != string::npos || combined.find("teeth") != string::npos)
            {
                return false;
            }
            return combined.find("shirt") != string::npos || combined.find("top") != string::npos ||
                   combined.find("jacket") != string::npos || combined.find("coat") != string::npos ||
                   combined.find("cape") != string::npos || combined.find("cloth") != string::npos ||
                   combined.find("dress") != string::npos || combined.find("skirt") != string::npos ||
                   combined.find("sweater") != string::npos || combined.find("hoodie") != string::npos ||
                   combined.find("tunic") != string::npos;
        };

        const vector<Render*>& renders = ResolveSkinRenders(mesh);
        const vector<uint32_t>& indices = mesh->GetIndices();
        if (renders.empty() || indices.empty() || m_bind_vertices.empty())
        {
            return;
        }

        // Compute character bind-pose anatomical axes and key joint positions
        const size_t joint_count = skeleton.bind_inverse_global_matrices.size();
        vector<Matrix> bind_globals(joint_count, Matrix::Identity);
        for (size_t i = 0; i < joint_count; ++i)
        {
            bind_globals[i] = skeleton.bind_inverse_global_matrices[i].Inverted();
        }

        auto find_any_joint = [&](initializer_list<const char*> names) -> int32_t
        {
            for (const char* candidate : names)
            {
                int32_t idx = FindJointIndex(skeleton, candidate);
                if (idx >= 0)
                {
                    return idx;
                }
            }
            return -1;
        };

        const int32_t j_pelvis     = find_any_joint({ "pelvis", "hips", "mixamorig:Hips" });
        const int32_t j_spine1     = find_any_joint({ "spine_01", "spine", "mixamorig:Spine" });
        const int32_t j_spine2     = find_any_joint({ "spine_02", "spine1", "mixamorig:Spine1" });
        const int32_t j_spine3     = find_any_joint({ "spine_03", "spine2", "chest", "mixamorig:Spine2" });
        const int32_t j_neck       = find_any_joint({ "neck_01", "neck", "mixamorig:Neck" });
        const int32_t j_upperarm_l = find_any_joint({ "upperarm_l", "upperarm.l", "leftarm", "mixamorig:LeftArm" });
        const int32_t j_lowerarm_l = find_any_joint({ "lowerarm_l", "lowerarm.l", "leftforearm", "mixamorig:LeftForeArm" });
        const int32_t j_upperarm_r = find_any_joint({ "upperarm_r", "upperarm.r", "rightarm", "mixamorig:RightArm" });
        const int32_t j_lowerarm_r = find_any_joint({ "lowerarm_r", "lowerarm.r", "rightforearm", "mixamorig:RightForeArm" });

        Vector3 up_axis = Vector3::Up;
        Vector3 right_axis = Vector3::Right;
        Vector3 neck_bind = Vector3::Zero;
        float shoulder_width = 0.0f;
        bool has_neck = false;
        if (j_pelvis >= 0 && j_neck >= 0)
        {
            Vector3 p_pelvis = bind_globals[j_pelvis].GetTranslation();
            neck_bind = bind_globals[j_neck].GetTranslation();
            has_neck = true;
            Vector3 spine_dir = neck_bind - p_pelvis;
            if (spine_dir.LengthSquared() > 1e-4f)
            {
                up_axis = spine_dir.Normalized();
            }
        }
        if (j_upperarm_l >= 0 && j_upperarm_r >= 0)
        {
            Vector3 span = bind_globals[j_upperarm_l].GetTranslation() - bind_globals[j_upperarm_r].GetTranslation();
            span -= up_axis * Vector3::Dot(span, up_axis);
            if (span.LengthSquared() > 1e-4f)
            {
                right_axis = span.Normalized();
                shoulder_width = span.Length();
            }
        }

        // Collect all cloth surfaces
        for (Render* render : renders)
        {
            if (!render || !render->GetEntity())
            {
                continue;
            }
            const string entity_name = render->GetEntity()->GetObjectName();
            const string mat_name = render->GetMaterialName();
            if (!is_cloth_garment(entity_name, mat_name))
            {
                continue;
            }

            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& sub_range = mesh->GetSubMesh(sub_idx).root;
            const uint32_t v_off = sub_range.vertex_offset;
            const uint32_t v_cnt = sub_range.vertex_count;
            if (v_cnt == 0 || v_off + v_cnt > m_bind_vertices.size())
            {
                continue;
            }

            ClothSurface surf;
            surf.sub_mesh_index = sub_idx;
            surf.vertex_offset  = v_off;
            surf.vertex_count   = v_cnt;
            surf.shirt = to_lower(entity_name + " " + mat_name).find("shirt") != string::npos;

            // Use the same proxy for both fabric layers and for split UV seams.
            struct GridKey
            {
                int32_t x, y, z;
                bool operator==(const GridKey& o) const { return x == o.x && y == o.y && z == o.z; }
            };
            struct GridHash
            {
                size_t operator()(const GridKey& k) const
                {
                    size_t h = static_cast<size_t>(k.x) * 73856093u;
                    h ^= static_cast<size_t>(k.y) * 19349663u;
                    h ^= static_cast<size_t>(k.z) * 83492791u;
                    return h;
                }
            };

            // First compute garment bind centroid & vertical span
            float y_min = numeric_limits<float>::max();
            float y_max = -numeric_limits<float>::max();
            Vector3 centroid = Vector3::Zero;
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[v_off + v];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                const float h = Vector3::Dot(p, up_axis);
                y_min = min(y_min, h);
                y_max = max(y_max, h);
                centroid += p;
            }
            centroid /= static_cast<float>(v_cnt);

            const float cell_size = surf.shirt ? 0.033f : 0.052f;
            unordered_map<GridKey, uint32_t, GridHash> cell_map;
            cell_map.reserve(512);
            vector<float> best_outward;

            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[v_off + v];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                const Vector3 n = bv.get_normal();
                Vector3 radial = p - centroid;
                radial -= up_axis * Vector3::Dot(radial, up_axis);
                const float outward_score = Vector3::Dot(n, radial.LengthSquared() > 1e-6f ? radial.Normalized() : n);

                const GridKey key
                {
                    static_cast<int32_t>(floorf(p.x / cell_size)),
                    static_cast<int32_t>(floorf(p.y / cell_size)),
                    static_cast<int32_t>(floorf(p.z / cell_size))
                };
                auto it = cell_map.find(key);
                if (it == cell_map.end())
                {
                    const uint32_t pid = static_cast<uint32_t>(surf.positions.size());
                    cell_map.emplace(key, pid);
                    surf.positions.push_back(p);
                    surf.prev_positions.push_back(p);
                    surf.particle_rep_vertex.push_back(v);
                    best_outward.push_back(outward_score);
                }
                else
                {
                    // Prefer outermost wall vertex as the proxy node's reference vertex so proxy normals always face outward
                    const uint32_t pid = it->second;
                    if (outward_score > best_outward[pid])
                    {
                        best_outward[pid] = outward_score;
                        surf.particle_rep_vertex[pid] = v;
                        surf.positions[pid] = p;
                        surf.prev_positions[pid] = p;
                    }
                }
            }

            const uint32_t p_cnt = static_cast<uint32_t>(surf.positions.size());
            if (p_cnt < 12)
            {
                continue;
            }

            surf.skinned_positions.resize(p_cnt);
            surf.skinned_normals.resize(p_cnt);
            surf.displacements.resize(p_cnt, Vector3::Zero);
            surf.inv_mass.resize(p_cnt, 1.0f);
            surf.max_distance.resize(p_cnt, 0.03f);
            surf.anim_drive.resize(p_cnt, 0.08f);

            const float height_span = max(y_max - y_min, 0.10f);
            const Vector3 neck_center = has_neck ? neck_bind : (centroid + up_axis * (y_max - Vector3::Dot(centroid, up_axis)));

            // The sleeves, collar and lined hem overlap visible skin or trousers. Keep these
            // exactly skinned, with a soft transition to the two loose torso panels.
            auto mobility = [&](const Vector3& pos)
            {
                if (!surf.shirt)
                {
                    return 1.0f;
                }
                auto ramp = [](float x)
                {
                    const float t = clamp(x, 0.0f, 1.0f);
                    return t * t * (3.0f - 2.0f * t);
                };
                const float h = (y_max - Vector3::Dot(pos, up_axis)) / height_span;
                const float x = fabsf(Vector3::Dot(pos - neck_center, right_axis));
                const float width = shoulder_width > 0.0f ? shoulder_width : 0.60f * height_span;
                return ramp((h - 0.31f) / 0.095f) * ramp((0.65f - h) / 0.115f) * ramp((0.335f - x / width) / 0.16f);
            };

            for (uint32_t p = 0; p < p_cnt; ++p)
            {
                const Vector3& pos = surf.positions[p];
                const Vector3 nor = m_bind_vertices[v_off + surf.particle_rep_vertex[p]].get_normal();
                const float h_from_top = clamp((y_max - Vector3::Dot(pos, up_axis)) / height_span, 0.0f, 1.0f);

                Vector3 rel_neck = pos - neck_center;
                rel_neck -= up_axis * Vector3::Dot(rel_neck, up_axis);
                const float neck_radial = rel_neck.Length();
                const float lateral = fabsf(Vector3::Dot(pos - centroid, right_axis));
                const float up_facing = Vector3::Dot(nor, up_axis);

                // Collar ring & top deltoid shoulder ridge stay cleanly seated on the body so fabric never slips or opens gaps
                if (mobility(pos) == 0.0f || (h_from_top < 0.11f && neck_radial < 0.165f) || (h_from_top < 0.17f && up_facing > 0.30f))
                {
                    surf.inv_mass[p]     = 0.0f;
                    surf.max_distance[p] = 0.0f;
                    surf.anim_drive[p]   = 1.0f;
                    continue;
                }

                surf.free_particles.push_back(p);
                if (surf.shirt)
                {
                    surf.max_distance[p] = 0.009f + 0.016f * h_from_top;
                    surf.anim_drive[p] = 0.065f;
                    continue;
                }

                const float shoulder_top = clamp((up_facing - 0.15f) / 0.45f, 0.0f, 1.0f) * clamp(1.0f - h_from_top / 0.32f, 0.0f, 1.0f);
                const float sleeve_mask  = clamp((lateral - 0.19f) / 0.08f, 0.0f, 1.0f);
                const float drape_t      = clamp((h_from_top - 0.12f) / 0.80f, 0.0f, 1.0f);

                float max_d = 0.008f + 0.036f * drape_t;
                float drive = 0.24f - 0.19f * drape_t;

                max_d = max_d * (1.0f - 0.65f * shoulder_top) * (1.0f - 0.30f * sleeve_mask);
                drive = drive + 0.24f * shoulder_top + 0.08f * sleeve_mask;

                surf.inv_mass[p]     = 1.0f;
                surf.max_distance[p] = clamp(max_d, 0.004f, 0.044f);
                surf.anim_drive[p]   = clamp(drive, 0.035f, 0.50f);
            }

            // There is no constraint work between two pinned particles.
            const float stretch_r2 = (cell_size * 1.75f) * (cell_size * 1.75f);
            const float bend_r2    = (cell_size * 2.50f) * (cell_size * 2.50f);
            for (uint32_t a = 0; a < p_cnt; ++a)
            {
                for (uint32_t b = a + 1; b < p_cnt; ++b)
                {
                    if (surf.inv_mass[a] + surf.inv_mass[b] == 0.0f)
                    {
                        continue;
                    }
                    const float d2 = (surf.positions[b] - surf.positions[a]).LengthSquared();
                    if (d2 <= stretch_r2 && d2 > 1e-6f)
                    {
                        surf.stretch_constraints.push_back({ a, b, sqrtf(d2) });
                    }
                    else if (d2 <= bend_r2 && d2 > stretch_r2)
                    {
                        surf.bend_constraints.push_back({ a, b, sqrtf(d2) });
                    }
                }
            }

            // Interleave independent edges so the CPU can overlap the solver's
            // square roots and divides. Each movable particle sees its edges in
            // the original order. Pinned endpoints are read-only throughout.
            auto interleave = [&](vector<ClothConstraint>& edges)
            {
                if (edges.empty()) return;
                vector<uint32_t> next(p_cnt, 0);
                vector<uint32_t> level(edges.size());
                vector<size_t> starts;
                for (size_t i = 0; i < edges.size(); ++i)
                {
                    const auto& edge = edges[i];
                    const uint32_t step = max(next[edge.a], next[edge.b]);
                    if (surf.inv_mass[edge.a] > 0.0f) next[edge.a] = step + 1;
                    if (surf.inv_mass[edge.b] > 0.0f) next[edge.b] = step + 1;
                    level[i] = step;
                    if (step == starts.size()) starts.push_back(0);
                    ++starts[step];
                }
                size_t offset = 0;
                for (size_t& start : starts)
                {
                    const size_t count = start;
                    start = offset;
                    offset += count;
                }
                vector<ClothConstraint> ordered(edges.size());
                for (size_t i = 0; i < edges.size(); ++i)
                    ordered[starts[level[i]]++] = edges[i];
                edges.swap(ordered);
            };
            interleave(surf.stretch_constraints);
            interleave(surf.bend_constraints);

            // A compact cubic kernel reaches zero with zero slope. Store its derivatives in the
            // bind tangent plane, so shading follows the moving folds without welding UV seams.
            const float inv_r2 = 1.0f / (4.0f * cell_size * cell_size);
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const auto& bv = m_bind_vertices[v_off + v];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                const float drape = mobility(p);
                if (drape <= 0.0f)
                {
                    continue;
                }

                const Vector3 u = bv.get_tangent();
                const Vector3 w = Vector3::Cross(bv.get_normal(), u);
                const uint32_t first = static_cast<uint32_t>(surf.influences.size());
                float sum = 0.0f, sum_u = 0.0f, sum_v = 0.0f;
                for (uint32_t k = 0; k < p_cnt; ++k)
                {
                    const Vector3 offset = surf.positions[k] - p;
                    const float f = 1.0f - offset.LengthSquared() * inv_r2;
                    if (f <= 0.0f)
                    {
                        continue;
                    }
                    const float weight = f * f * f;
                    const Vector3 grad = offset * (6.0f * inv_r2 * f * f);
                    const float du = Vector3::Dot(grad, u);
                    const float dv = Vector3::Dot(grad, w);
                    surf.influences.push_back({ k, weight, du, dv });
                    sum   += weight;
                    sum_u += du;
                    sum_v += dv;
                }

                if (sum < 1e-5f)
                {
                    surf.influences.resize(first);
                    continue;
                }
                const uint32_t end = static_cast<uint32_t>(surf.influences.size());
                const float du = (mobility(p + u * 0.001f) - mobility(p - u * 0.001f)) * 500.0f;
                const float dv = (mobility(p + w * 0.001f) - mobility(p - w * 0.001f)) * 500.0f;
                // Pinned particles contribute to the normalization above, but
                // their displacement and slope contributions are always zero.
                uint32_t kept = first;
                for (uint32_t i = first; i < end; ++i)
                {
                    ClothInfluence inf = surf.influences[i];
                    if (surf.inv_mass[inf.particle] == 0.0f) continue;
                    const float normalized = inf.weight / sum;
                    inf.du = (inf.du - normalized * sum_u) * drape / sum + normalized * du;
                    inf.dv = (inf.dv - normalized * sum_v) * drape / sum + normalized * dv;
                    inf.weight = normalized * drape;
                    surf.influences[kept++] = inf;
                }
                surf.influences.resize(kept);
                surf.vertex_bindings.push_back({ v_off + v, first, kept });
            }

            m_cloth_state.surfaces.push_back(move(surf));
        }

        if (m_cloth_state.surfaces.empty())
        {
            return;
        }

        // Auto-calibrate skeleton body collision capsules in bind pose from the garment vertices
        auto add_capsule = [&](int32_t ja, int32_t jb, const Vector3& off_a, const Vector3& off_b, float min_r, float max_r, float inset)
        {
            if (ja < 0 || jb < 0)
            {
                return;
            }
            const Vector3 pa = bind_globals[ja].GetTranslation() + off_a;
            const Vector3 pb = bind_globals[jb].GetTranslation() + off_b;
            const Vector3 ab = pb - pa;
            const float ab_len_sq = ab.LengthSquared();
            if (ab_len_sq < 1e-5f)
            {
                return;
            }

            float min_dist = numeric_limits<float>::max();
            for (const ClothSurface& surf : m_cloth_state.surfaces)
            {
                for (const Vector3& pt : surf.positions)
                {
                    const float t = clamp(Vector3::Dot(pt - pa, ab) / ab_len_sq, 0.0f, 1.0f);
                    const Vector3 closest = pa + ab * t;
                    const float d = (pt - closest).Length();
                    if (d < min_dist)
                    {
                        min_dist = d;
                    }
                }
            }

            const float radius = clamp(min_dist - inset, min_r, max_r);
            // Convert offsets into each joint's local frame so they follow joint rotation accurately
            const Vector3 local_off_a = bind_globals[ja].Inverted().GetRotation() * off_a;
            const Vector3 local_off_b = bind_globals[jb].Inverted().GetRotation() * off_b;
            m_cloth_state.capsules.push_back({ ja, jb, local_off_a, local_off_b, radius });
        };

        const int32_t torso_top = j_spine3 >= 0 ? j_spine3 : (j_neck >= 0 ? j_neck : j_spine2);
        const int32_t torso_mid = j_spine2 >= 0 && j_spine2 != torso_top ? j_spine2 : j_spine1;
        add_capsule(j_pelvis, torso_mid, Vector3::Zero, Vector3::Zero, 0.07f, 0.135f, 0.008f);
        add_capsule(torso_mid, torso_top, Vector3::Zero, Vector3::Zero, 0.075f, 0.145f, 0.008f);
        add_capsule(torso_mid, torso_top, right_axis * 0.055f, right_axis * 0.055f, 0.055f, 0.115f, 0.007f);
        add_capsule(torso_mid, torso_top, -right_axis * 0.055f, -right_axis * 0.055f, 0.055f, 0.115f, 0.007f);
        m_cloth_state.torso_capsules = static_cast<uint32_t>(m_cloth_state.capsules.size());
        add_capsule(j_upperarm_l, j_lowerarm_l, Vector3::Zero, Vector3::Zero, 0.036f, 0.068f, 0.006f);
        add_capsule(j_upperarm_r, j_lowerarm_r, Vector3::Zero, Vector3::Zero, 0.036f, 0.068f, 0.006f);
        const int32_t hand_l = find_any_joint({ "hand_l", "hand.l", "lefthand", "mixamorig:LeftHand" });
        const int32_t hand_r = find_any_joint({ "hand_r", "hand.r", "righthand", "mixamorig:RightHand" });
        add_capsule(j_lowerarm_l, hand_l, Vector3::Zero, Vector3::Zero, 0.055f, 0.065f, 0.006f);
        add_capsule(j_lowerarm_r, hand_r, Vector3::Zero, Vector3::Zero, 0.055f, 0.065f, 0.006f);
        add_capsule(hand_l, find_any_joint({ "middle_03.l", "middle_03_l" }), Vector3::Zero, Vector3::Zero, 0.05f, 0.06f, 0.006f);
        add_capsule(hand_r, find_any_joint({ "middle_03.r", "middle_03_r" }), Vector3::Zero, Vector3::Zero, 0.05f, 0.06f, 0.006f);
        // Raised thighs come close to the front panel during high steps and car entry.
        add_capsule(find_any_joint({ "thigh_l", "thigh.l", "mixamorig:LeftUpLeg" }),
            find_any_joint({ "calf_l", "calf.l", "mixamorig:LeftLeg" }), Vector3::Zero, Vector3::Zero, 0.105f, 0.115f, 0.006f);
        add_capsule(find_any_joint({ "thigh_r", "thigh.r", "mixamorig:RightUpLeg" }),
            find_any_joint({ "calf_r", "calf.r", "mixamorig:RightLeg" }), Vector3::Zero, Vector3::Zero, 0.105f, 0.115f, 0.006f);
    }

    void Animator::StepSkinnedCloth(Mesh* mesh, const Skeleton& skeleton, float delta_time)
    {
        if (!m_cloth_enabled || m_cloth_state.surfaces.empty() || m_cloth_state.built_mesh != mesh)
        {
            return;
        }
        if (m_skinned_vertices.empty() || m_global_matrices.size() < skeleton.bind_inverse_global_matrices.size())
        {
            return;
        }

        // Build live body collision capsules in character-local space with precomputed segment & AABB terms
        struct LiveCapsule
        {
            Vector3 a;
            Vector3 ab;
            __m128 aabb_min;
            __m128 aabb_max;
            float inv_ab_len_sq;
            float radius;
            float radius_sq;
        };
        LiveCapsule live_capsules[12];
        struct LimbGuard
        {
            __m128 min_local, max_local;
            float radius, reach_sq;
        };
        LimbGuard limb_guards[12];
        uint32_t capsule_count = 0;
        for (const ClothCapsuleSpec& spec : m_cloth_state.capsules)
        {
            if (capsule_count >= 12)
            {
                break;
            }
            if (spec.joint_a < 0 || spec.joint_b < 0 ||
                spec.joint_a >= static_cast<int32_t>(m_global_matrices.size()) ||
                spec.joint_b >= static_cast<int32_t>(m_global_matrices.size()))
            {
                continue;
            }
            const Matrix& ma = m_global_matrices[spec.joint_a];
            const Matrix& mb = m_global_matrices[spec.joint_b];
            const Vector3 a = ma.GetTranslation() + ma.GetRotation() * spec.offset_a;
            const Vector3 b = mb.GetTranslation() + mb.GetRotation() * spec.offset_b;
            const Vector3 ab = b - a;
            const float ab_len_sq = ab.LengthSquared();
            const Vector3 r_vec(spec.radius, spec.radius, spec.radius);
            // The shirt fades back to skinning over 4 cm outside the limb guard.
            // Bound the full fade in capsule-local space, including both end caps.
            const float guard = max(spec.radius + 0.045f, 0.105f);
            const float reach = guard + 0.04f;
            limb_guards[capsule_count] =
            {
                _mm_sub_ps(_mm_min_ps(_mm_setzero_ps(), ab.Simd()), _mm_set1_ps(reach)),
                _mm_add_ps(_mm_max_ps(_mm_setzero_ps(), ab.Simd()), _mm_set1_ps(reach)),
                guard, reach * reach
            };
            live_capsules[capsule_count++] =
            {
                a,
                ab,
                (Vector3(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z)) - r_vec).Simd(),
                (Vector3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)) + r_vec).Simd(),
                ab_len_sq > 1e-6f ? (1.0f / ab_len_sq) : 0.0f,
                spec.radius,
                spec.radius * spec.radius
            };
        }

        // Transform world gravity (-9.81 Y) and live environment wind into character-local space
        const Quaternion world_rot  = m_cloth_state.cached_world.GetRotation().Normalized();
        const Quaternion inv_rot    = world_rot.Conjugate();
        const Vector3 gravity_local = inv_rot * Vector3(0.0f, -9.81f, 0.0f);
        const Vector3 world_pos     = m_cloth_state.cached_world.GetTranslation() + Vector3(0.0f, 1.3f, 0.0f);
        const Vector3 wind_world    = Environment::SampleWind(world_pos, m_cloth_state.time) * m_cloth_exposure;
        const Vector3 wind_local    = inv_rot * wind_world;
        const float wind_speed      = wind_local.Length();
        const Vector3 wind_dir      = wind_speed > 1e-4f ? (wind_local / wind_speed) : Vector3::Zero;

        Matrix frame_carry = Matrix::Identity;
        bool use_carry = false;
        if (m_cloth_state.has_prev_world && m_cloth_exposure > 0.0f)
        {
            frame_carry = m_cloth_state.prev_world * m_cloth_state.cached_world.Inverted();
            const float jump_sq = frame_carry.GetTranslation().LengthSquared();
            use_carry = jump_sq < 2.25f; // ignore teleports
        }
        m_cloth_state.prev_world = m_cloth_state.cached_world;
        m_cloth_state.has_prev_world = true;

        const float clamped_dt = clamp(delta_time > 0.0f ? delta_time : (1.0f / 60.0f), 1.0f / 240.0f, 1.0f / 30.0f);
        m_cloth_state.time += clamped_dt;

        const SkeletalMeshBinding* binding = mesh ? mesh->GetSkeletalMeshBinding() : nullptr;

        for (ClothSurface& surf : m_cloth_state.surfaces)
        {
            if (binding && surf.sub_mesh_index != numeric_limits<uint32_t>::max() && !IsSubMeshActive(*binding, surf.sub_mesh_index))
            {
                surf.settled = false;
                continue;
            }
            const uint32_t p_cnt = static_cast<uint32_t>(surf.positions.size());
            if (surf.vertex_offset + surf.vertex_count > m_skinned_vertices.size())
            {
                continue;
            }

            // Read freshly skinned target positions and normals for each welded cloth particle
            for (uint32_t p = 0; p < p_cnt; ++p)
            {
                const RHI_Vertex_PosTexNorTan& sv = m_skinned_vertices[surf.vertex_offset + surf.particle_rep_vertex[p]];
                surf.skinned_positions[p] = Vector3(sv.pos[0], sv.pos[1], sv.pos[2]);
                // Constraints never move pinned nodes. Set their targets once
                // per pose and leave them out of integration and collision scans.
                if (surf.inv_mass[p] <= 0.0f)
                {
                    surf.positions[p] = surf.skinned_positions[p];
                    surf.prev_positions[p] = surf.skinned_positions[p];
                }
                else
                {
                    surf.skinned_normals[p] = sv.get_normal();
                }
            }

            // Precompute live posed constraint lengths once per frame instead of recomputing per substep*iteration
            surf.posed_stretch_lengths.resize(surf.stretch_constraints.size());
            for (size_t ci = 0; ci < surf.stretch_constraints.size(); ++ci)
            {
                const ClothConstraint& c = surf.stretch_constraints[ci];
                const float length = (surf.skinned_positions[c.b] - surf.skinned_positions[c.a]).Length();
                // Leave a little slack when skinning compresses the fabric across a bend.
                const float slack = surf.shirt ? clamp(c.rest_length - length, 0.0f, 0.10f * length) * 0.25f : 0.0f;
                surf.posed_stretch_lengths[ci] = length + slack;
            }
            surf.posed_bend_lengths.resize(surf.bend_constraints.size());
            for (size_t ci = 0; ci < surf.bend_constraints.size(); ++ci)
            {
                const ClothConstraint& c = surf.bend_constraints[ci];
                surf.posed_bend_lengths[ci] = (surf.skinned_positions[c.b] - surf.skinned_positions[c.a]).Length();
            }

            const bool warm_start = !surf.settled;
            if (warm_start)
            {
                surf.positions      = surf.skinned_positions;
                surf.prev_positions = surf.skinned_positions;
                surf.settled        = true;
            }
            else if (use_carry)
            {
                // Carry simulated cloth smoothly across world rotation/translation for genuine inertial swing
                for (uint32_t p : surf.free_particles)
                {
                    const Vector3 carried_pos  = surf.positions[p] * frame_carry;
                    const Vector3 carried_prev = surf.prev_positions[p] * frame_carry;
                    const float carry = (surf.shirt ? 0.16f : 0.65f) * m_cloth_exposure;
                    surf.positions[p]      = Vector3::Lerp(surf.positions[p], carried_pos, carry);
                    surf.prev_positions[p] = Vector3::Lerp(surf.prev_positions[p], carried_prev, carry);
                }
            }

            const int substeps   = warm_start ? 16 : (clamped_dt > (1.0f / 75.0f) ? 2 : 1);
            const int iterations = warm_start ? 4 : 3;
            const float sub_dt   = warm_start ? (1.0f / 60.0f) : (clamped_dt / static_cast<float>(substeps));
            const float sub_dt2  = sub_dt * sub_dt;
            const float damping  = warm_start ? 0.78f : 0.84f;

            const float alpha_stretch = 0.00025f / sub_dt2;
            const float alpha_bend    = 0.0035f / sub_dt2;

            // The interleaved order preserves every dependency. Apply both
            // corrections immediately, with the original direction and weights.
            auto solve_constraints = [&](const vector<ClothConstraint>& constraints, const vector<float>& lengths, float alpha)
            {
                for (size_t i = 0; i < constraints.size(); ++i)
                {
                    const uint32_t a = constraints[i].a;
                    const uint32_t b = constraints[i].b;
                    const float posed = lengths[i];
                    const float wa = surf.inv_mass[a];
                    const float wb = surf.inv_mass[b];
                    const float w_sum = wa + wb;
                    if (w_sum <= 0.0f || posed < 1e-5f)
                        continue;

                    const Vector3 diff = surf.positions[b] - surf.positions[a];
                    const float dist = diff.Length();
                    if (dist < 1e-6f)
                        continue;

                    // Divide xyz for the direction and w for the correction
                    // in one instruction, without approximating either quotient.
                    const __m128 numer = _mm_insert_ps(diff.Simd(), _mm_set_ss(dist - posed), 0x30);
                    const __m128 denom = _mm_insert_ps(_mm_set1_ps(dist), _mm_set_ss(w_sum + alpha), 0x30);
                    const __m128 result = _mm_div_ps(numer, denom);
                    const Vector3 dir(result);
                    const float corr = _mm_cvtss_f32(simd::splat<3>(result));
                    if (wa > 0.0f)
                        surf.positions[a] += dir * (corr * wa);
                    if (wb > 0.0f)
                        surf.positions[b] -= dir * (corr * wb);
                }
            };

            for (int step = 0; step < substeps; ++step)
            {
                // 1. Predict particle positions under gravity, inertia and wind.
                for (uint32_t p : surf.free_particles)
                {
                    const Vector3 cur = surf.positions[p];
                    Vector3 vel = (cur - surf.prev_positions[p]) * damping;
                    surf.prev_positions[p] = cur;

                    Vector3 next_pos = cur + vel + gravity_local * (0.95f * sub_dt2);

                    // Live environment wind billowing across loose cloth (zero force in calm studio air)
                    if (!warm_start && wind_speed > 0.15f)
                    {
                        const float phase = cur.x * 11.0f + cur.y * 9.0f + cur.z * 10.0f;
                        const float n_dot_w = Vector3::Dot(surf.skinned_normals[p], wind_dir);
                        if (surf.shirt)
                        {
                            // Vary pressure along the flow. A moving band of lifted fabric
                            // relaxes behind the gust, even if the wind speed is steady.
                            const float time = m_cloth_state.time;
                            const Vector3& rest = surf.skinned_positions[p];
                            const float wave = 24.0f * Vector3::Dot(rest, wind_dir) + 42.0f * rest.y - 14.0f * time;
                            const float gust = sinf(4.0f * time + phase);
                            const float pressure = 0.60f + n_dot_w + 1.75f * sinf(wave + gust);
                            const Vector3 force = wind_dir * (0.35f + 0.15f * gust) + surf.skinned_normals[p] * pressure;
                            next_pos += force * (wind_speed * 4.5f * sub_dt2);
                        }
                        else
                        {
                            const float gust = 0.65f + 0.35f * sinf(m_cloth_state.time * (3.2f + wind_speed * 0.25f) + phase);
                            const float flutter = sinf(m_cloth_state.time * (8.5f + wind_speed * 0.45f) + phase * 1.7f);
                            const float loose_w = clamp((surf.max_distance[p] - 0.006f) / 0.024f, 0.0f, 1.0f);
                            const Vector3 aero = wind_dir * (wind_speed * 0.50f * gust) +
                                surf.skinned_normals[p] * (wind_speed * (0.28f * n_dot_w + 0.18f * flutter));
                            next_pos += aero * (surf.inv_mass[p] * loose_w * sub_dt2);
                        }
                    }

                    // Smooth animation drive keeps garment following torso & breathing motion with calm gravity drape
                    const float drive = surf.anim_drive[p] * (warm_start ? 0.28f : 0.36f);
                    next_pos = Vector3::Lerp(next_pos, surf.skinned_positions[p], drive);

                    surf.positions[p] = next_pos;
                }

                // 2. Pose-relative XPBD stretch and bend, followed by body contacts.
                for (int iter = 0; iter < iterations; ++iter)
                {
                    solve_constraints(surf.stretch_constraints, surf.posed_stretch_lengths, alpha_stretch);
                    solve_constraints(surf.bend_constraints, surf.posed_bend_lengths, alpha_bend);

                    // Body capsule collisions + skinned backstop + max-distance tether
                    for (uint32_t p : surf.free_particles)
                    {
                        Vector3 pos = surf.positions[p];

                        // Skeleton body capsules
                        for (uint32_t ci = 0; ci < capsule_count; ++ci)
                        {
                            const LiveCapsule& cap = live_capsules[ci];
                            const __m128 point = pos.Simd();
                            if (_mm_movemask_ps(_mm_or_ps(_mm_cmplt_ps(point, cap.aabb_min), _mm_cmpgt_ps(point, cap.aabb_max))))
                            {
                                continue;
                            }
                            const float t = (cap.inv_ab_len_sq > 0.0f) ? clamp(Vector3::Dot(pos - cap.a, cap.ab) * cap.inv_ab_len_sq, 0.0f, 1.0f) : 0.0f;
                            const Vector3 closest = cap.a + cap.ab * t;
                            const Vector3 delta = pos - closest;
                            const float dist_sq = delta.LengthSquared();
                            if (dist_sq < cap.radius_sq && dist_sq > 1e-10f)
                            {
                                const float dist = sqrtf(dist_sq);
                                pos = closest + delta * (cap.radius / dist);
                            }
                        }

                        // Limit inward travel at each proxy node against the current skinned surface.
                        const Vector3& ref_pos = surf.skinned_positions[p];
                        const Vector3& ref_nor = surf.skinned_normals[p];
                        const Vector3 offset = pos - ref_pos;
                        const float signed_normal_dist = Vector3::Dot(offset, ref_nor);
                        if (signed_normal_dist < 0.0f)
                        {
                            pos -= ref_nor * signed_normal_dist;
                        }

                        // Max-distance tether prevents explosive stretching during extreme motion
                        const Vector3 final_off = pos - ref_pos;
                        const float max_d = surf.max_distance[p];
                        const float off_sq = final_off.LengthSquared();
                        if (off_sq > max_d * max_d && off_sq > 1e-10f)
                        {
                            pos = ref_pos + final_off * (max_d / sqrtf(off_sq));
                        }

                        surf.positions[p] = pos;
                    }
                }
            }

            // 3. Transfer the displacement and its slope to the skinned garment.
            for (uint32_t p : surf.free_particles)
            {
                surf.displacements[p] = surf.positions[p] - surf.skinned_positions[p];
            }

            // ResolveSkinnedCloth emits at most one binding per vertex. The
            // solver is finished, so each transfer reads the same displacements
            // and writes an independent vertex. Keep surfaces in their original order.
            auto transfer_vertex = [&](const ClothVertexBinding& bind)
            {
                auto& dst = m_skinned_vertices[bind.vertex];
                float freedom = 1.0f;
                if (surf.shirt)
                {
                    // Return to skinning near passing limbs so the fabric doesn't catch
                    // on a hand swinging back or a knee lifting into a seat.
                    const __m128 pos = simd::load3(dst.pos);
                    for (uint32_t i = m_cloth_state.torso_capsules; i < capsule_count; ++i)
                    {
                        const LiveCapsule& cap = live_capsules[i];
                        const LimbGuard& guard = limb_guards[i];
                        const __m128 local = _mm_sub_ps(pos, cap.a.Simd());
                        if (_mm_movemask_ps(_mm_or_ps(_mm_cmplt_ps(local, guard.min_local), _mm_cmpgt_ps(local, guard.max_local))))
                            continue;
                        const __m128 ab = cap.ab.Simd();
                        const float along = clamp(simd::dot3(local, ab) * cap.inv_ab_len_sq, 0.0f, 1.0f);
                        const __m128 delta = _mm_sub_ps(local, _mm_mul_ps(ab, _mm_set1_ps(along)));
                        const float d2 = simd::dot3(delta, delta);
                        if (d2 < guard.reach_sq)
                        {
                            const float t = max(0.0f, (sqrtf(d2) - guard.radius) / 0.04f);
                            if (t == 0.0f)
                                return;
                            freedom = min(freedom, t * t * (3.0f - 2.0f * t));
                        }
                    }
                    if (freedom <= 0.0f)
                    {
                        return;
                    }
                }

                __m128 offset = _mm_setzero_ps(), slope_u = offset, slope_v = offset;
                for (uint32_t i = bind.first; i < bind.end; ++i)
                {
                    const ClothInfluence& inf = surf.influences[i];
                    const __m128 delta = surf.displacements[inf.particle].Simd();
                    offset = _mm_add_ps(offset, _mm_mul_ps(delta, _mm_set1_ps(inf.weight)));
                    slope_u = _mm_add_ps(slope_u, _mm_mul_ps(delta, _mm_set1_ps(inf.du)));
                    slope_v = _mm_add_ps(slope_v, _mm_mul_ps(delta, _mm_set1_ps(inf.dv)));
                }

                const Vector3 disp(offset), du(slope_u), dv(slope_v);
                const Vector3 n = dst.get_normal();
                const Vector3 u = dst.get_tangent();
                const Vector3 v = Vector3::Cross(n, u);
                const Vector3 tangent = u + du * freedom;
                const Vector3 normal = Vector3::Cross(tangent, v + dv * freedom);
                if (Vector3::Dot(normal, n) > 0.1f)
                {
                    dst.set_normal(normal.Normalized());
                    dst.set_tangent(tangent.Normalized());
                }
                dst.pos[0] += disp.x * freedom;
                dst.pos[1] += disp.y * freedom;
                dst.pos[2] += disp.z * freedom;
            };
            auto transfer = [&](uint32_t first, uint32_t last)
            {
                for (uint32_t i = first; i < last; ++i)
                    transfer_vertex(surf.vertex_bindings[i]);
            };
            const uint32_t count = static_cast<uint32_t>(surf.vertex_bindings.size());
            if (count >= 1024)
                ThreadPool::ParallelLoop(move(transfer), count);
            else
                transfer(0, count);
        }
    }

    void Animator::ResetProceduralEyes()
    {
        m_eye_state = {};
        m_strand_hair.Destroy();
    }

    void Animator::ResolveProceduralEyes(Mesh* mesh, const Skeleton& skeleton)
    {
        if (!mesh || m_eye_state.built_mesh == mesh)
        {
            return;
        }

        m_eye_state = {};
        m_eye_state.built_mesh = mesh;

        auto to_lower = [](string value)
        {
            for (char& ch : value)
            {
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            }
            return value;
        };

        // Resolve head joint index
        const char* head_candidates[] = { "head", "Head", "mixamorig:Head", "neck_01" };
        for (const char* cand : head_candidates)
        {
            int32_t idx = FindJointIndex(skeleton, cand);
            if (idx >= 0)
            {
                m_eye_state.head_joint = idx;
                break;
            }
        }
        if (m_eye_state.head_joint < 0 || m_bind_vertices.empty())
        {
            return;
        }

        const vector<Render*>& renders = ResolveSkinRenders(mesh);
        if (renders.empty())
        {
            return;
        }

        // Seed per-entity PRNG so multiple characters never blink or glance in robotic unison
        uint32_t seed = 0x5A17E3u;
        if (GetEntity())
        {
            uint64_t id = GetEntity()->GetObjectId();
            seed ^= static_cast<uint32_t>(id ^ (id >> 32));
        }
        m_eye_state.rng_state = seed != 0u ? seed : 0x5A17E3u;

        // 1. Locate eyeball submesh(es) (specifically mh_eyes / cornea â€” excluding tearline & eyeshell)
        vector<Render*> eyeball_renders;
        vector<Render*> head_skin_renders;
        vector<Render*> upper_lash_renders;
        vector<Render*> lower_lash_renders;
        vector<Render*> eyeshell_renders;
        vector<Render*> tearline_renders;
        vector<Render*> eyebrow_renders;
        vector<Render*> beard_renders;
        vector<Render*> teeth_renders;
        vector<Render*> hair_renders;

        for (Render* render : renders)
        {
            if (!render || !render->GetEntity())
            {
                continue;
            }
            const string ename = to_lower(render->GetEntity()->GetObjectName());
            const string mname = to_lower(render->GetMaterialName());
            const string both  = ename + " " + mname;

            if (mname.find("tearline") != string::npos || mname.find("eyeedge") != string::npos)
            {
                tearline_renders.push_back(render);
                continue;
            }
            if (mname.find("eyeshell") != string::npos)
            {
                eyeshell_renders.push_back(render);
            }
            else if (mname.find("eyelashes_upper") != string::npos || (mname.find("eyelash") != string::npos && mname.find("lower") == string::npos))
            {
                upper_lash_renders.push_back(render);
            }
            else if (mname.find("eyelashes_lower") != string::npos)
            {
                lower_lash_renders.push_back(render);
            }
            else if (mname.find("eyebrow") != string::npos || mname.find("brow") != string::npos)
            {
                eyebrow_renders.push_back(render);
            }
            else if (mname.find("beard") != string::npos || mname.find("stubble") != string::npos || mname.find("mustache") != string::npos)
            {
                beard_renders.push_back(render);
            }
            else if (mname.find("teeth") != string::npos)
            {
                teeth_renders.push_back(render);
            }
            else if (mname.find("mh_hair") != string::npos || (mname.find("hair") != string::npos && mname.find("brow") == string::npos && mname.find("lash") == string::npos && mname.find("beard") == string::npos))
            {
                hair_renders.push_back(render);
            }
            else if (mname.find("mh_eyes") != string::npos || mname.find("cornea") != string::npos || (mname.find("eye") != string::npos && mname.find("brow") == string::npos && mname.find("lash") == string::npos && mname.find("shell") == string::npos))
            {
                eyeball_renders.push_back(render);
            }
            else if (mname.find("mh_face") != string::npos || (both.find("head") != string::npos && mname.find("teeth") == string::npos && mname.find("caruncle") == string::npos && mname.find("hair") == string::npos && mname.find("brow") == string::npos && mname.find("beard") == string::npos))
            {
                head_skin_renders.push_back(render);
            }
        }

        if (eyeball_renders.empty())
        {
            return;
        }

        // Compute exact geometric sphere centers via bounding-box midpoint (unaffected by front-heavy iris tessellation!)
        Vector3 min_l(numeric_limits<float>::max());
        Vector3 max_l(-numeric_limits<float>::max());
        Vector3 min_r(numeric_limits<float>::max());
        Vector3 max_r(-numeric_limits<float>::max());
        uint32_t cnt_l = 0;
        uint32_t cnt_r = 0;

        auto get_submesh_range = [&](Render* r, uint32_t& out_off, uint32_t& out_cnt) -> bool
        {
            const uint32_t sub_idx = r->GetSubMeshIndex();
            if (sub_idx >= mesh->GetSubMeshCount())
            {
                return false;
            }
            const GeometryRange& range = mesh->GetSubMesh(sub_idx).root;
            out_off = range.vertex_offset;
            out_cnt = range.vertex_count;
            return out_cnt > 0 && out_off + out_cnt <= m_bind_vertices.size();
        };

        // First find overall eye midpoint X so left/right split works even if mesh is slightly offset
        float mid_x = 0.0f;
        uint32_t total_eye_verts = 0;
        for (Render* r : eyeball_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                mid_x += m_bind_vertices[v_off + v].pos[0];
                ++total_eye_verts;
            }
        }
        if (total_eye_verts < 16)
        {
            return;
        }
        mid_x /= static_cast<float>(total_eye_verts);

        for (Render* r : eyeball_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                if (p.x >= mid_x)
                {
                    min_l = Vector3::Min(min_l, p);
                    max_l = Vector3::Max(max_l, p);
                    ++cnt_l;
                    m_eye_state.left_eye_vertices.push_back(gidx);
                }
                else
                {
                    min_r = Vector3::Min(min_r, p);
                    max_r = Vector3::Max(max_r, p);
                    ++cnt_r;
                    m_eye_state.right_eye_vertices.push_back(gidx);
                }
            }
        }
        if (cnt_l < 8 || cnt_r < 8)
        {
            return;
        }

        const Vector3 center_l = (min_l + max_l) * 0.5f;
        const Vector3 center_r = (min_r + max_r) * 0.5f;
        const Vector3 eye_mid  = (center_l + center_r) * 0.5f;

        // Average eyeball radius
        float rad_sum = 0.0f;
        for (uint32_t gidx : m_eye_state.left_eye_vertices)
        {
            const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
            rad_sum += (Vector3(bv.pos[0], bv.pos[1], bv.pos[2]) - center_l).Length();
        }
        const float eye_radius = clamp(rad_sum / static_cast<float>(m_eye_state.left_eye_vertices.size()), 0.009f, 0.018f);

        // Compute orthonormal anatomical eye basis (eye_right, eye_up, eye_forward) in bind pose
        const Matrix head_bind = skeleton.bind_inverse_global_matrices[m_eye_state.head_joint].Inverted();
        const Vector3 head_pos = head_bind.GetTranslation();

        Vector3 eye_right = (center_r - center_l);
        if (eye_right.LengthSquared() < 1e-6f)
        {
            return;
        }
        eye_right = eye_right.Normalized();

        Vector3 eye_up = Vector3::Up;
        const int32_t j_pelvis = FindJointIndex(skeleton, "pelvis");
        if (j_pelvis >= 0)
        {
            const Vector3 p_pelvis = skeleton.bind_inverse_global_matrices[j_pelvis].Inverted().GetTranslation();
            Vector3 spine = head_pos - p_pelvis;
            spine -= eye_right * Vector3::Dot(spine, eye_right);
            if (spine.LengthSquared() > 1e-4f)
            {
                eye_up = spine.Normalized();
            }
        }

        Vector3 eye_forward = eye_mid - head_pos;
        eye_forward -= eye_right * Vector3::Dot(eye_forward, eye_right);
        eye_forward -= eye_up * Vector3::Dot(eye_forward, eye_up);
        if (eye_forward.LengthSquared() < 1e-6f)
        {
            eye_forward = Vector3::Cross(eye_right, eye_up);
        }
        eye_forward = eye_forward.Normalized();
        // Re-orthogonalize eye_up strictly orthogonal to eye_right and eye_forward
        eye_up = (eye_up - eye_right * Vector3::Dot(eye_up, eye_right) - eye_forward * Vector3::Dot(eye_up, eye_forward)).Normalized();

        m_eye_state.eye_center_l = center_l;
        m_eye_state.eye_center_r = center_r;
        m_eye_state.eye_right    = eye_right;
        m_eye_state.eye_up       = eye_up;
        m_eye_state.eye_forward  = eye_forward;
        m_eye_state.eye_radius   = eye_radius;
        m_eye_state.half_ipd     = clamp((center_r - center_l).Length() * 0.5f, 0.022f, 0.045f);

        // 2. Sculpt smooth anatomical eyelid weights on head skin, upper/lower eyelashes, and eyeshell
        auto classify_eye_side = [&](const Vector3& p, uint8_t& out_side, Vector3& out_center)
        {
            const float dl = (p - center_l).LengthSquared();
            const float dr = (p - center_r).LengthSquared();
            if (dl <= dr)
            {
                out_side = 0;
                out_center = center_l;
            }
            else
            {
                out_side = 1;
                out_center = center_r;
            }
        };

        const float pi_half = 1.57079632679f;

        // The tear film is a separate strip on the lid margin. Use the same
        // deformation field for both surfaces, without adding it to scalp collision.
        auto bind_lids = [&](Render* r)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                return;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);

                uint8_t side = 0;
                Vector3 c = center_l;
                classify_eye_side(p, side, c);

                const Vector3 rel = p - c;
                const float dx = Vector3::Dot(rel, eye_right);
                const float dy = Vector3::Dot(rel, eye_up);
                const float dz = Vector3::Dot(rel, eye_forward);

                // Strictly over the front eye socket (never back of socket, temple, or nose bridge)
                if (dz < 0.20f * eye_radius || dz > 2.20f * eye_radius)
                {
                    continue;
                }
                const float ax = fabsf(dx) / (1.48f * eye_radius);
                if (ax >= 1.0f)
                {
                    continue;
                }

                const float hx = powf(cosf(ax * pi_half), 0.90f);
                const float hz = clamp((dz - 0.20f * eye_radius) / (0.65f * eye_radius), 0.0f, 1.0f);

                float uw = 0.0f;
                float lw = 0.0f;

                // Upper eyelid: peaks along upper margin (dy ~ 0.15..0.48 R) and tapers cleanly to 0 before the brow (1.08 R)
                if (dy > -0.10f * eye_radius && dy < 1.12f * eye_radius)
                {
                    const float ny = dy / eye_radius;
                    float vy = 0.0f;
                    if (ny < 0.25f)
                    {
                        vy = clamp((ny + 0.10f) / 0.35f, 0.0f, 1.0f);
                    }
                    else
                    {
                        const float t = clamp((ny - 0.25f) / 0.87f, 0.0f, 1.0f);
                        vy = cosf(t * pi_half);
                        vy = vy * vy;
                    }
                    uw = hx * hz * vy;
                }

                // Lower eyelid: gentle subtle lift (0.16 max) when blinking
                if (dy < -0.08f * eye_radius && dy > -0.92f * eye_radius)
                {
                    const float ny = -dy / eye_radius;
                    float vy = 0.0f;
                    if (ny < 0.30f)
                    {
                        vy = clamp((ny - 0.08f) / 0.22f, 0.0f, 1.0f);
                    }
                    else
                    {
                        const float t = clamp((ny - 0.30f) / 0.62f, 0.0f, 1.0f);
                        vy = cosf(t * pi_half);
                        vy = vy * vy;
                    }
                    lw = hx * hz * vy;
                }

                if (uw > 0.015f || lw > 0.015f)
                {
                    m_eye_state.eyelid_vertices.push_back({ gidx, side, uw, lw });
                }
            }
        };
        for (Render* r : head_skin_renders)
            bind_lids(r);
        for (Render* r : tearline_renders)
            bind_lids(r);

        // Upper eyelashes move in 100% lockstep with the upper eyelid margin
        for (Render* r : upper_lash_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                uint8_t side = 0;
                Vector3 c = center_l;
                classify_eye_side(p, side, c);
                const float ax = clamp(fabsf(Vector3::Dot(p - c, eye_right)) / (1.72f * eye_radius), 0.0f, 0.96f);
                const float hx = powf(cosf(ax * pi_half), 0.72f);
                m_eye_state.eyelid_vertices.push_back({ gidx, side, hx, 0.0f });
            }
        }

        // Lower eyelashes lift softly with the lower lid
        for (Render* r : lower_lash_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                uint8_t side = 0;
                Vector3 c = center_l;
                classify_eye_side(p, side, c);
                const float ax = clamp(fabsf(Vector3::Dot(p - c, eye_right)) / (1.72f * eye_radius), 0.0f, 0.96f);
                const float hx = powf(cosf(ax * pi_half), 0.72f);
                m_eye_state.eyelid_vertices.push_back({ gidx, side, 0.0f, hx });
            }
        }

        // Upper-eyelid occlusion shell follows upper lid cleanly
        for (Render* r : eyeshell_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                uint8_t side = 0;
                Vector3 c = center_l;
                classify_eye_side(p, side, c);
                const float dy = Vector3::Dot(p - c, eye_up);
                if (dy > 0.0f)
                {
                    const float ax = clamp(fabsf(Vector3::Dot(p - c, eye_right)) / (1.60f * eye_radius), 0.0f, 0.96f);
                    const float hx = powf(cosf(ax * pi_half), 0.80f);
                    const float vy = clamp(dy / (0.65f * eye_radius), 0.0f, 1.0f);
                    m_eye_state.eyelid_vertices.push_back({ gidx, side, hx * vy, 0.0f });
                }
            }
        }

        // 3. Sculpt smooth anatomical facial expression rig across head skin, eyebrows, beard stubble, and lower teeth
        const float face_scale = m_eye_state.half_ipd / 0.0315f;
        const float inv_s      = 1.0f / max(face_scale, 0.25f);
        auto gauss2 = [](float dx, float sx, float dy, float sy) -> float
        {
            const float u  = dx / sx;
            const float v  = dy / sy;
            const float r2 = u * u + v * v;
            return r2 < 9.0f ? expf(-0.5f * r2) : 0.0f;
        };
        auto smoothstep = [](float edge0, float edge1, float x) -> float
        {
            const float t = clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };

        auto add_facial_renders = [&](const vector<Render*>& list, bool is_brow_mesh, bool is_teeth_mesh)
        {
            for (Render* r : list)
            {
                uint32_t v_off = 0;
                uint32_t v_cnt = 0;
                if (!get_submesh_range(r, v_off, v_cnt))
                {
                    continue;
                }
                for (uint32_t v = 0; v < v_cnt; ++v)
                {
                    const uint32_t gidx = v_off + v;
                    const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                    const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                    const Vector3 rel = p - eye_mid;

                    // Normalized anatomical face coordinates (meters at standard IPD = 63mm)
                    const float fx = Vector3::Dot(rel, eye_right) * inv_s;
                    const float fy = Vector3::Dot(rel, eye_up) * inv_s;
                    const float fz = Vector3::Dot(rel, eye_forward) * inv_s;

                    if (is_teeth_mesh)
                    {
                        // Lower teeth track subtle jaw opening cleanly while upper teeth stay anchored
                        if (fy < -0.0715f)
                        {
                            FacialVertex fv;
                            fv.vertex_index = gidx;
                            fv.jaw          = 0.85f;
                            fv.is_teeth     = 1;
                            m_eye_state.facial_vertices.push_back(fv);
                        }
                        continue;
                    }

                    // Keep ears and back of cranium completely untouched
                    const float front_mask = smoothstep(-0.025f, 0.012f, fz);
                    if (front_mask <= 0.005f)
                    {
                        continue;
                    }

                    FacialVertex fv;
                    fv.vertex_index = gidx;
                    // Smooth signed ramp across centerline so inward brow knit never pinches at fx == 0
                    fv.side_sign    = clamp(fx / 0.012f, -1.0f, 1.0f);

                    // Brows: inner & outer regions (protect eye sockets below fy = +0.009 so upper lids never tear)
                    const float above_eye = is_brow_mesh ? 1.0f : smoothstep(0.009f, 0.016f, fy);
                    const float below_hairline = smoothstep(0.056f, 0.032f, fy);
                    const float brow_env = front_mask * above_eye * below_hairline;
                    if (brow_env > 0.005f)
                    {
                        fv.brow_inner_l = brow_env * gauss2(fx + 0.016f, 0.014f, fy - 0.021f, 0.013f);
                        fv.brow_inner_r = brow_env * gauss2(fx - 0.016f, 0.014f, fy - 0.021f, 0.013f);
                        fv.brow_outer_l = brow_env * gauss2(fx + 0.045f, 0.017f, fy - 0.020f, 0.013f);
                        fv.brow_outer_r = brow_env * gauss2(fx - 0.045f, 0.017f, fy - 0.020f, 0.013f);
                    }

                    if (!is_brow_mesh)
                    {
                        // Cheeks (zygomatic apple): stay outside nose bridge and below lower eye socket
                        const float off_nose = smoothstep(0.015f, 0.026f, fabsf(fx));
                        const float cheek_env = front_mask * off_nose;
                        if (cheek_env > 0.005f)
                        {
                            fv.cheek_l = cheek_env * gauss2(fx + 0.044f, 0.021f, fy + 0.034f, 0.022f);
                            fv.cheek_r = cheek_env * gauss2(fx - 0.044f, 0.021f, fy + 0.034f, 0.022f);
                        }

                        // Mouth corners (left = -fx, right = +fx, crease at fy = -0.075m)
                        const float mouth_front = smoothstep(-0.008f, 0.018f, fz);
                        if (mouth_front > 0.005f)
                        {
                            fv.mouth_corner_l = mouth_front * gauss2(fx + 0.030f, 0.016f, fy + 0.074f, 0.014f);
                            fv.mouth_corner_r = mouth_front * gauss2(fx - 0.030f, 0.016f, fy + 0.074f, 0.014f);

                            // Upper & lower lips split cleanly across mouth parting line (fy = -0.075m)
                            const float upper_split = smoothstep(-0.0765f, -0.0725f, fy);
                            const float lower_split = smoothstep(-0.0730f, -0.0775f, fy);
                            fv.upper_lip = mouth_front * upper_split * gauss2(fx, 0.023f, fy + 0.068f, 0.0085f);
                            fv.lower_lip = mouth_front * lower_split * gauss2(fx, 0.023f, fy + 0.082f, 0.0105f);

                            // Jaw & chin drop smoothly below the mouth parting crease, tapering before the neck
                            const float jaw_top    = smoothstep(-0.0730f, -0.0860f, fy);
                            const float jaw_bottom = smoothstep(-0.1450f, -0.1160f, fy);
                            const float jaw_side   = smoothstep(0.0720f, 0.0380f, fabsf(fx));
                            fv.jaw = mouth_front * jaw_top * jaw_bottom * jaw_side;

                            // Subtle nasalis / nostril flare for stern expression
                            const float nose_side = smoothstep(0.004f, 0.012f, fabsf(fx));
                            fv.nose_flare = mouth_front * nose_side * gauss2(fabsf(fx) - 0.015f, 0.009f, fy + 0.036f, 0.011f);
                        }

                        // Precompute dynamic anatomical wrinkle fields on head skin (forehead, glabella "11", crow's feet, nasolabial folds)
                        const float ax = fabsf(fx);
                        // 1. Forehead horizontal expression furrows (3 arched lines above brows)
                        const float fh_env = front_mask * smoothstep(0.022f, 0.030f, fy) * smoothstep(0.068f, 0.052f, fy) * smoothstep(0.058f, 0.036f, ax);
                        if (fh_env > 0.01f)
                        {
                            const float fh_arch  = fy - 0.0045f * (1.0f - clamp((ax - 0.024f) / 0.028f, 0.0f, 1.0f));
                            const float fh_phase = (fh_arch - 0.030f) * 520.0f; // ~3 natural horizontal furrows across forehead
                            fv.forehead_ridge = fh_env * sinf(fh_phase);
                            fv.forehead_slope = fh_env * cosf(fh_phase);
                        }

                        // 2. Glabella "11" vertical frown creases between the inner brows
                        const float gl_env = front_mask * smoothstep(0.006f, 0.013f, fy) * smoothstep(0.036f, 0.026f, fy) * smoothstep(0.024f, 0.013f, ax);
                        if (gl_env > 0.01f)
                        {
                            const float gl_phase = ax * 420.0f; // valleys near |fx| = 7.5mm, central pinch ridge at fx = 0
                            fv.glabella_ridge = gl_env * cosf(gl_phase);
                            fv.glabella_slope = gl_env * sinf(gl_phase) * fv.side_sign;
                        }

                        // 3. Lateral canthus crow's feet radiating at outer eye corners during Duchenne smile / squint
                        const float cf_env = front_mask * gauss2(ax - 0.054f, 0.011f, fy + 0.002f, 0.011f);
                        if (cf_env > 0.01f)
                        {
                            const float cf_ang = (fy + 0.002f) * 480.0f - (ax - 0.054f) * 140.0f;
                            fv.crows_feet_slope = cf_env * cosf(cf_ang);
                        }

                        // 4. Nasolabial smile fold curving from nostril wing down past mouth corner
                        const float nl_t = clamp((-0.034f - fy) / 0.044f, 0.0f, 1.0f);
                        const float nl_x = 0.018f + 0.020f * nl_t;
                        const float nl_d = ax - nl_x;
                        const float nl_env = front_mask * smoothstep(-0.084f, -0.072f, fy) * smoothstep(-0.026f, -0.038f, fy) * expf(-0.5f * (nl_d / 0.0068f) * (nl_d / 0.0068f));
                        if (nl_env > 0.01f)
                        {
                            const float u_nl = clamp(nl_d / 0.0068f, -2.5f, 2.5f);
                            fv.nasolabial_ridge = nl_env * (u_nl > 0.0f ? 0.85f : -0.75f) * expf(-0.35f * u_nl * u_nl);
                            fv.nasolabial_slope = nl_env * (1.0f - 0.35f * u_nl * u_nl) * fv.side_sign;
                        }
                    }

                    const float max_w = max({
                        fv.brow_inner_l, fv.brow_inner_r, fv.brow_outer_l, fv.brow_outer_r,
                        fv.cheek_l, fv.cheek_r, fv.mouth_corner_l, fv.mouth_corner_r,
                        fv.upper_lip, fv.lower_lip, fv.jaw, fv.nose_flare,
                        fabsf(fv.forehead_slope), fabsf(fv.glabella_slope), fabsf(fv.crows_feet_slope), fabsf(fv.nasolabial_slope)
                    });
                    if (max_w > 0.015f)
                    {
                        m_eye_state.facial_vertices.push_back(fv);
                    }
                }
            }
        };

        add_facial_renders(head_skin_renders, false, false);
        add_facial_renders(tearline_renders, false, false);
        add_facial_renders(eyebrow_renders,   true,  false);
        add_facial_renders(beard_renders,     false, false);
        add_facial_renders(teeth_renders,     false, true);

        // 4. Build true GTA-style strand-based hair & individual-hair 3D eyebrow groom
        if (!hair_renders.empty() && m_strand_hair.IsEnabled())
        {
            m_strand_hair.BuildFromHairRenders(
                GetEntity(),
                mesh,
                m_bind_vertices,
                hair_renders,
                head_skin_renders,
                eyebrow_renders,
                beard_renders,
                upper_lash_renders,
                lower_lash_renders,
                m_eye_state.head_joint,
                head_bind,
                head_pos,
                eye_mid,
                eye_up,
                eye_forward,
                face_scale
            );
        }

        // Fallback: collect loose hair tips & forehead bangs for card wind flutter if strand hair is disabled
        const Vector3 skull_center = head_pos + eye_up * (0.045f * face_scale) - eye_forward * (0.010f * face_scale);
        for (Render* r : hair_renders)
        {
            uint32_t v_off = 0;
            uint32_t v_cnt = 0;
            if (!get_submesh_range(r, v_off, v_cnt))
            {
                continue;
            }
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                const uint32_t gidx = v_off + v;
                const RHI_Vertex_PosTexNorTan& bv = m_bind_vertices[gidx];
                const Vector3 p(bv.pos[0], bv.pos[1], bv.pos[2]);
                const Vector3 rel_eye = p - eye_mid;
                const float fy = Vector3::Dot(rel_eye, eye_up) * inv_s;
                const float fz = Vector3::Dot(rel_eye, eye_forward) * inv_s;

                // Forehead bangs & outer hair silhouette get smooth flutter weight; inner scalp stays pinned
                const float rad = (p - skull_center).Length() * inv_s;
                const float outer_w = smoothstep(0.092f, 0.125f, rad);
                const float bang_w  = smoothstep(0.005f, 0.032f, fz) * smoothstep(0.095f, 0.040f, fy) * smoothstep(-0.010f, 0.025f, fy);
                const float sway_w  = clamp(max(outer_w * 0.75f, bang_w * 1.15f), 0.0f, 1.0f);
                if (sway_w > 0.05f)
                {
                    const float phase = p.x * 37.0f + p.y * 23.0f + p.z * 29.0f;
                    m_eye_state.hair_wind_vertices.push_back({ gidx, sway_w, phase });
                }
            }
        }

        m_eye_state.valid = true;
    }

    void Animator::StepProceduralEyes(Mesh* mesh, const Skeleton& skeleton, float delta_time)
    {
        if (!m_procedural_eyes_enabled || !m_eyes_active || !m_eye_state.valid || m_eye_state.built_mesh != mesh)
        {
            return;
        }
        if (m_eye_state.head_joint < 0 ||
            m_eye_state.head_joint >= static_cast<int32_t>(m_global_matrices.size()) ||
            m_eye_state.head_joint >= static_cast<int32_t>(skeleton.bind_inverse_global_matrices.size()))
        {
            return;
        }

        const float dt = clamp(delta_time > 0.0f ? delta_time : (1.0f / 60.0f), 0.0f, 0.05f);
        m_eye_state.clock += dt;

        // Deterministic fast xorshift32 PRNG in [0, 1]
        auto next_rand = [&]() -> float
        {
            uint32_t x = m_eye_state.rng_state;
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            m_eye_state.rng_state = x;
            return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
        };

        // 1. Update organic human gaze saccades (crisp ~65ms shifts + calm steady fixation + micro-saccades)
        m_eye_state.gaze_timer -= dt;
        if (m_eye_state.gaze_timer <= 0.0f)
        {
            m_eye_state.gaze_start_yaw   = m_eye_state.gaze_yaw;
            m_eye_state.gaze_start_pitch = m_eye_state.gaze_pitch;
            m_eye_state.gaze_move_t      = 0.0f;

            const float r_type = next_rand();
            if (fabsf(m_eye_state.gaze_start_yaw) > 0.10f || r_type < 0.62f)
            {
                // Calm attentive forward gaze with subtle natural offset
                m_eye_state.gaze_target_yaw   = (next_rand() * 2.0f - 1.0f) * 0.044f;
                m_eye_state.gaze_target_pitch = (next_rand() * 2.0f - 1.0f) * 0.026f;
                m_eye_state.gaze_timer        = 1.2f + next_rand() * 1.6f;
            }
            else
            {
                // Natural side/up/down glance (clearly alive, never extreme wall-eyed)
                const float dir = (next_rand() < 0.5f) ? -1.0f : 1.0f;
                m_eye_state.gaze_target_yaw   = dir * (0.11f + next_rand() * 0.11f); // +/- 6.3..12.6 deg
                m_eye_state.gaze_target_pitch = (next_rand() * 2.0f - 1.0f) * 0.085f; // +/- 4.9 deg
                m_eye_state.gaze_timer        = 0.45f + next_rand() * 0.85f;

                // Humans naturally trigger a blink on ~45% of larger gaze shifts
                const float jump = fabsf(m_eye_state.gaze_target_yaw - m_eye_state.gaze_start_yaw);
                if (jump > 0.11f && m_eye_state.blink_phase < 0.0f && next_rand() < 0.45f)
                {
                    m_eye_state.blink_timer = 0.0f;
                }
            }
            const float amplitude = fabsf(m_eye_state.gaze_target_yaw - m_eye_state.gaze_start_yaw);
            m_eye_state.gaze_move_duration = 0.038f + 0.18f * amplitude + next_rand() * 0.012f;
        }

        if (m_eye_state.gaze_move_t < 1.0f)
        {
            m_eye_state.gaze_move_t = min(1.0f, m_eye_state.gaze_move_t + dt / max(m_eye_state.gaze_move_duration, 0.02f));
            const float u = m_eye_state.gaze_move_t;
            const float smooth = u * u * (3.0f - 2.0f * u);
            m_eye_state.gaze_yaw   = m_eye_state.gaze_start_yaw + (m_eye_state.gaze_target_yaw - m_eye_state.gaze_start_yaw) * smooth;
            m_eye_state.gaze_pitch = m_eye_state.gaze_start_pitch + (m_eye_state.gaze_target_pitch - m_eye_state.gaze_start_pitch) * smooth;
        }

        // Tiny physiological fixation micro-saccade drift so eyes feel genuinely alive even while fixating
        const float micro_yaw   = sinf(m_eye_state.clock * 1.7f) * 0.0055f + sinf(m_eye_state.clock * 4.3f) * 0.0025f;
        const float micro_pitch = cosf(m_eye_state.clock * 1.3f) * 0.0038f + sinf(m_eye_state.clock * 3.1f) * 0.0018f;

        // 1b. Smoothly blend active emotion preset + living idle micro-expressions + optional conversational talking visemes
        FacialRigPose target_face = EvaluateEmotionPreset(m_emotion_name, m_emotion_intensity);
        if (m_talking_enabled)
        {
            // Natural multi-syllable conversational viseme stream with realistic breath pauses and brow emphasis
            const float tc = m_eye_state.clock;
            const float phrase_gate = clamp((sinf(tc * 0.92f) + 0.42f) * 2.2f, 0.0f, 1.0f);
            const float syl_a       = max(0.0f, sinf(tc * 7.8f + sinf(tc * 2.1f) * 1.4f));
            const float syl_b       = max(0.0f, sinf(tc * 11.4f + 1.3f)) * 0.55f;
            const float bilabial    = clamp((sinf(tc * 5.3f + 2.4f) - 0.68f) * 3.8f, 0.0f, 1.0f);
            const float jaw_viseme  = clamp((syl_a * 0.72f + syl_b * 0.35f) * (1.0f - bilabial * 0.92f), 0.0f, 1.0f) * phrase_gate;
            const float round_v     = max(0.0f, sinf(tc * 4.1f + 0.7f)) * phrase_gate * (1.0f - bilabial * 0.7f);
            const float wide_v      = max(0.0f, -sinf(tc * 3.6f + 1.9f)) * phrase_gate;
            const float brow_accent = max(0.0f, sinf(tc * 1.85f + 0.4f)) * phrase_gate * 0.36f;

            target_face.jaw_open      = max(target_face.jaw_open, jaw_viseme * 0.68f);
            target_face.lip_press     = max(target_face.lip_press, bilabial * phrase_gate * 0.58f);
            target_face.lip_round     = clamp(target_face.lip_round + round_v * 0.65f, 0.0f, 1.0f);
            target_face.smile_l      += wide_v * 0.24f;
            target_face.smile_r      += wide_v * 0.24f;
            target_face.brow_inner_l += brow_accent;
            target_face.brow_inner_r += brow_accent;
            target_face.brow_outer_l += brow_accent * 0.75f;
            target_face.brow_outer_r += brow_accent * 0.75f;
        }
        else if (m_emotion_name == "neutral")
        {
            // Subtle organic living micro-expressions + permanent human facial asymmetry (no Photoshop-mirrored wax bust!)
            const float tc = m_eye_state.clock;
            // A short brow accent as attention shifts, then settle during fixation.
            const float glance = fabsf(m_eye_state.gaze_yaw) * (1.0f - m_look_at_blend);
            const float micro_brow = glance * 0.65f + sinf(tc * 0.42f) * 0.022f;
            const float micro_smile = 0.06f + max(0.0f, sinf(tc * 0.29f + 0.8f)) * 0.09f;
            target_face.brow_inner_l +=  0.045f + micro_brow;
            target_face.brow_inner_r += -0.020f + micro_brow * 0.88f;
            target_face.brow_outer_l +=  0.030f + micro_brow * 0.65f;
            target_face.brow_outer_r += -0.012f + micro_brow * 0.58f;
            target_face.eye_squint   += 0.055f + micro_smile * 0.45f;
            target_face.smile_l      += micro_smile * 1.08f;
            target_face.smile_r      += micro_smile * 0.86f;
            target_face.cheek_raise  += micro_smile * 0.48f;
        }

        const float face_speed = m_talking_enabled ? 18.0f : 7.5f;
        const float face_alpha = 1.0f - expf(-dt * face_speed);
        auto damp_f = [&](float& cur, float dst) { cur += (dst - cur) * face_alpha; };
        FacialRigPose& fp = m_eye_state.current_face;
        damp_f(fp.brow_inner_l, target_face.brow_inner_l);
        damp_f(fp.brow_inner_r, target_face.brow_inner_r);
        damp_f(fp.brow_outer_l, target_face.brow_outer_l);
        damp_f(fp.brow_outer_r, target_face.brow_outer_r);
        damp_f(fp.brow_knit,    target_face.brow_knit);
        damp_f(fp.eye_squint,   target_face.eye_squint);
        damp_f(fp.eye_widen,    target_face.eye_widen);
        damp_f(fp.cheek_raise,  target_face.cheek_raise);
        damp_f(fp.smile_l,      target_face.smile_l);
        damp_f(fp.smile_r,      target_face.smile_r);
        damp_f(fp.lip_press,    target_face.lip_press);
        damp_f(fp.lip_round,    target_face.lip_round);
        damp_f(fp.jaw_open,     target_face.jaw_open);
        damp_f(fp.nose_scrunch, target_face.nose_scrunch);
        damp_f(fp.head_tilt,    target_face.head_tilt);
        damp_f(fp.head_pitch,   target_face.head_pitch);

        // 2. Update organic human eyelid blinking (fast 55ms close, 20ms hold, silky 110ms open, occasional double blink!)
        float blink_amount = 0.0f;
        if (m_eye_state.blink_phase < 0.0f)
        {
            m_eye_state.blink_timer -= dt;
            if (m_eye_state.blink_timer <= 0.0f)
            {
                m_eye_state.blink_phase    = 0.0f;
                m_eye_state.blink_duration = 0.185f + next_rand() * 0.065f;
            }
        }
        else
        {
            m_eye_state.blink_phase += dt;
            const float t_norm = m_eye_state.blink_phase / max(m_eye_state.blink_duration, 0.08f);
            if (t_norm >= 1.0f)
            {
                m_eye_state.blink_phase = -1.0f;
                if (m_eye_state.pending_double_blink)
                {
                    m_eye_state.pending_double_blink = false;
                    m_eye_state.blink_timer = 0.14f + next_rand() * 0.08f;
                }
                else
                {
                    m_eye_state.pending_double_blink = (next_rand() < 0.16f);
                    m_eye_state.blink_timer = 2.6f + next_rand() * 2.8f;
                }
            }
            else if (t_norm < 0.30f)
            {
                // Crisp fast close
                const float c = t_norm / 0.30f;
                blink_amount = c * c * (3.0f - 2.0f * c);
            }
            else if (t_norm < 0.42f)
            {
                // Brief natural full closure
                blink_amount = 1.0f;
            }
            else
            {
                // Smooth relaxed opening
                const float o = (t_norm - 0.42f) / 0.58f;
                const float inv = 1.0f - o;
                blink_amount = inv * inv * (3.0f - 2.0f * inv);
            }
        }

        // 3. Compute exact live posed left/right eyeball centers & orthonormal head eye basis directly from skinned vertices
        // (100% exact across any head bone rotation or glTF inverse-bind convention, zero pivot drift or lid twitch!)
        Vector3 min_l(numeric_limits<float>::max());
        Vector3 max_l(-numeric_limits<float>::max());
        Vector3 min_r(numeric_limits<float>::max());
        Vector3 max_r(-numeric_limits<float>::max());
        for (uint32_t gidx : m_eye_state.left_eye_vertices)
        {
            if (gidx < m_skinned_vertices.size())
            {
                const RHI_Vertex_PosTexNorTan& sv = m_skinned_vertices[gidx];
                const Vector3 p(sv.pos[0], sv.pos[1], sv.pos[2]);
                min_l = Vector3::Min(min_l, p);
                max_l = Vector3::Max(max_l, p);
            }
        }
        for (uint32_t gidx : m_eye_state.right_eye_vertices)
        {
            if (gidx < m_skinned_vertices.size())
            {
                const RHI_Vertex_PosTexNorTan& sv = m_skinned_vertices[gidx];
                const Vector3 p(sv.pos[0], sv.pos[1], sv.pos[2]);
                min_r = Vector3::Min(min_r, p);
                max_r = Vector3::Max(max_r, p);
            }
        }

        const Vector3 center_l = (min_l + max_l) * 0.5f;
        const Vector3 center_r = (min_r + max_r) * 0.5f;
        const Vector3 eye_mid  = (center_l + center_r) * 0.5f;

        Vector3 e_right = center_r - center_l;
        if (e_right.LengthSquared() < 1e-6f)
        {
            return;
        }
        e_right = e_right.Normalized();

        const Matrix head_rot_delta = m_global_matrices[m_eye_state.head_joint] * skeleton.bind_inverse_global_matrices[m_eye_state.head_joint];
        const Vector3 head_origin   = m_global_matrices[m_eye_state.head_joint].GetTranslation();
        Vector3 e_up = (head_rot_delta.GetRotation() * m_eye_state.eye_up);
        e_up -= e_right * Vector3::Dot(e_up, e_right);
        e_up = (e_up.LengthSquared() > 1e-6f) ? e_up.Normalized() : Vector3::Up;

        Vector3 e_fwd = eye_mid - head_origin;
        e_fwd -= e_right * Vector3::Dot(e_fwd, e_right);
        e_fwd -= e_up * Vector3::Dot(e_fwd, e_up);
        if (e_fwd.LengthSquared() < 1e-6f)
        {
            e_fwd = head_rot_delta.GetRotation() * m_eye_state.eye_forward;
            e_fwd -= e_right * Vector3::Dot(e_fwd, e_right);
            e_fwd -= e_up * Vector3::Dot(e_fwd, e_up);
        }
        e_fwd = e_fwd.Normalized();
        e_up  = (e_up - e_right * Vector3::Dot(e_up, e_right) - e_fwd * Vector3::Dot(e_up, e_fwd)).Normalized();

        // Handedness-independent basis rotation helper (pitch downward around e_right, then yaw around e_up)
        auto rotate_in_eye_basis = [&](const Vector3& v, float cos_p, float sin_p, float cos_y, float sin_y) -> Vector3
        {
            const float rx = Vector3::Dot(v, e_right);
            const float ry = Vector3::Dot(v, e_up);
            const float rz = Vector3::Dot(v, e_fwd);
            const float ry1 = ry * cos_p - rz * sin_p;
            const float rz1 = ry * sin_p + rz * cos_p;
            const float rx2 = rx * cos_y + rz1 * sin_y;
            const float rz2 = -rx * sin_y + rz1 * cos_y;
            return e_right * rx2 + e_up * ry1 + e_fwd * rz2;
        };

        // Converge on nearby targets. Use the projected eye separation so the correction
        // falls off for oblique views and stays independent of model scale.
        float convergence = 0.0f;
        if (m_look_at_blend > 0.001f)
        {
            const Matrix world_to_model = m_cached_world_matrix.Inverted();
            const Vector3 target_local  = m_look_at_target * world_to_model;
            Vector3 to_target = target_local - eye_mid;
            if (to_target.LengthSquared() > 1e-5f)
            {
                const float target_distance = to_target.Length();
                to_target = to_target.Normalized();
                const float tx = Vector3::Dot(to_target, e_right);
                const float ty = Vector3::Dot(to_target, e_up);
                const float tz = Vector3::Dot(to_target, e_fwd);
                const float front_factor = clamp((tz + 0.15f) / 0.45f, 0.0f, 1.0f);
                const float baseline = Vector3::Dot(center_r - center_l, e_right);
                convergence = clamp(0.5f * baseline * max(tz, 0.0f) / target_distance, -0.055f, 0.055f) * m_look_at_blend;
                const float desired_ey = clamp(atan2f(tx, max(tz, 0.20f)), -0.38f, 0.38f) * front_factor;
                const float desired_ep = clamp(atan2f(-ty, sqrtf(tx * tx + max(tz, 0.20f) * max(tz, 0.20f))), -0.24f, 0.24f) * front_factor;

                const float eye_alpha = 1.0f - expf(-dt * 22.0f);
                m_eye_state.look_eye_yaw   += (desired_ey - m_eye_state.look_eye_yaw) * eye_alpha;
                m_eye_state.look_eye_pitch += (desired_ep - m_eye_state.look_eye_pitch) * eye_alpha;

                // Subtle natural blink on rapid wide gaze shifts
                if (fabsf(desired_ey - m_eye_state.prev_look_eye_yaw) > 0.22f && m_eye_state.blink_phase < 0.0f && m_eye_state.blink_timer > 0.4f)
                {
                    m_eye_state.blink_timer = 0.0f;
                }
                m_eye_state.prev_look_eye_yaw = m_eye_state.look_eye_yaw;
            }
        }
        else
        {
            const float decay = 1.0f - expf(-dt * 8.0f);
            m_eye_state.look_eye_yaw   *= (1.0f - decay);
            m_eye_state.look_eye_pitch *= (1.0f - decay);
        }

        // Retain small refixations at partial tracking weights, suppress them at full lock.
        const float free_gaze = 1.0f - m_look_at_blend * m_look_at_blend;
        const float live_yaw   = (m_eye_state.gaze_yaw * free_gaze + m_eye_state.look_eye_yaw * m_look_at_blend) + micro_yaw;
        const float live_pitch = (m_eye_state.gaze_pitch * free_gaze + m_eye_state.look_eye_pitch * m_look_at_blend) + micro_pitch;

        const float cos_ep = cosf(live_pitch);
        const float sin_ep = sinf(live_pitch);

        auto apply_eyeball_rotation = [&](const vector<uint32_t>& verts, const Vector3& center, float yaw)
        {
            const float cos_ey = cosf(yaw);
            const float sin_ey = sinf(yaw);
            for (uint32_t gidx : verts)
            {
                if (gidx >= m_skinned_vertices.size())
                {
                    continue;
                }
                RHI_Vertex_PosTexNorTan& v = m_skinned_vertices[gidx];
                const Vector3 rel = Vector3(v.pos[0], v.pos[1], v.pos[2]) - center;
                const Vector3 p_new = center + rotate_in_eye_basis(rel, cos_ep, sin_ep, cos_ey, sin_ey);
                v.pos[0] = p_new.x;
                v.pos[1] = p_new.y;
                v.pos[2] = p_new.z;
                v.set_normal(rotate_in_eye_basis(v.get_normal(), cos_ep, sin_ep, cos_ey, sin_ey).Normalized());
                v.set_tangent(rotate_in_eye_basis(v.get_tangent(), cos_ep, sin_ep, cos_ey, sin_ey).Normalized());
            }
        };
        apply_eyeball_rotation(m_eye_state.left_eye_vertices, center_l, live_yaw + convergence);
        apply_eyeball_rotation(m_eye_state.right_eye_vertices, center_r, live_yaw - convergence);

        // 5. Spherical eyelid blinking + subtle natural upper-eyelid gaze tracking + relaxed human lid tone & subtle L/R asymmetry
        const float lid_gaze_follow = clamp(live_pitch * 0.45f, -0.06f, 0.09f);
        // Clamp eye_widen gently so upper lid lifts cleanly without ever exposing the reddish inner conjunctival margin
        const float emo_upper = 0.008f + fp.eye_squint * 0.14f - fp.eye_widen * 0.088f;
        const float emo_lower = -0.018f - fp.eye_squint * 0.16f + fp.eye_widen * 0.025f;
        const float upper_angle = blink_amount * 0.78f + (lid_gaze_follow + emo_upper) * (1.0f - blink_amount);
        const float lower_angle = -blink_amount * 0.14f + emo_lower * (1.0f - blink_amount);
        const float corneal_clearance = sinf(blink_amount * 3.14159265f) * 0.00140f;
        const float widen_tuck        = max(0.0f, -upper_angle) * 0.0055f;

        if (fabsf(upper_angle) > 1e-4f || fabsf(lower_angle) > 1e-4f)
        {
            for (const EyelidVertex& ev : m_eye_state.eyelid_vertices)
            {
                if (ev.vertex_index >= m_skinned_vertices.size())
                {
                    continue;
                }
                const float side_asym = (ev.eye_side == 0 ? 0.007f : -0.007f) * (1.0f - blink_amount);
                const float angle = (upper_angle + side_asym) * ev.upper_weight + lower_angle * ev.lower_weight;
                if (fabsf(angle) < 1e-5f)
                {
                    continue;
                }

                const Vector3& center = (ev.eye_side == 0) ? center_l : center_r;
                RHI_Vertex_PosTexNorTan& v = m_skinned_vertices[ev.vertex_index];
                const Vector3 rel = Vector3(v.pos[0], v.pos[1], v.pos[2]) - center;

                const float cp = cosf(angle);
                const float sp = sinf(angle);
                Vector3 rot_rel = rotate_in_eye_basis(rel, cp, sp, 1.0f, 0.0f);
                // Tiny outward spherical clearance over the convex cornea during mid-blink so lid skin never clips eyeball
                if (ev.upper_weight > 0.0f && corneal_clearance > 0.0f)
                {
                    rot_rel += e_fwd * (corneal_clearance * ev.upper_weight);
                }
                // Subtle inward crease tuck on wide eyes so the red inner lid rim stays neatly hidden behind the lashes
                if (ev.upper_weight > 0.0f && widen_tuck > 0.0f)
                {
                    rot_rel -= e_fwd * (widen_tuck * ev.upper_weight);
                }

                const Vector3 p_new = center + rot_rel;
                v.pos[0] = p_new.x;
                v.pos[1] = p_new.y;
                v.pos[2] = p_new.z;
                v.set_normal(rotate_in_eye_basis(v.get_normal(), cp, sp, 1.0f, 0.0f).Normalized());
                v.set_tangent(rotate_in_eye_basis(v.get_tangent(), cp, sp, 1.0f, 0.0f).Normalized());
            }
        }

        // 6. Anatomical facial expression deformation + dynamic expression wrinkles (skin + eyebrows + beard stubble + lower teeth in lockstep)
        const float face_energy =
            fabsf(fp.brow_inner_l) + fabsf(fp.brow_inner_r) + fabsf(fp.brow_outer_l) + fabsf(fp.brow_outer_r) +
            fabsf(fp.brow_knit) + fabsf(fp.cheek_raise) + fabsf(fp.smile_l) + fabsf(fp.smile_r) +
            fabsf(fp.lip_press) + fabsf(fp.lip_round) + fabsf(fp.jaw_open) + fabsf(fp.nose_scrunch) + fabsf(fp.eye_squint);
        if (face_energy > 1e-4f && !m_eye_state.facial_vertices.empty())
        {
            const float s = m_eye_state.half_ipd / 0.0315f;
            const float avg_smile = (fp.smile_l + fp.smile_r) * 0.5f;
            const float w_forehead   = clamp((max(0.0f, fp.brow_inner_l) + max(0.0f, fp.brow_inner_r) + max(0.0f, fp.brow_outer_l) + max(0.0f, fp.brow_outer_r)) * 0.30f, 0.0f, 1.2f);
            const float w_glabella   = clamp(fp.brow_knit, 0.0f, 1.2f);
            const float w_crows_feet = clamp(fp.eye_squint * 0.72f + fp.cheek_raise * 0.45f, 0.0f, 1.2f);
            const float w_nasolabial = clamp(fp.cheek_raise * 0.65f + max(0.0f, avg_smile) * 0.55f, 0.0f, 1.2f);

            for (const FacialVertex& fv : m_eye_state.facial_vertices)
            {
                if (fv.vertex_index >= m_skinned_vertices.size())
                {
                    continue;
                }

                float dx = 0.0f; // along e_right (+right, -left)
                float dy = 0.0f; // along e_up (+up, -down)
                float dz = 0.0f; // along e_fwd (+forward, -back)

                if (fv.is_teeth)
                {
                    dy -= fv.jaw * fp.jaw_open * 0.0085f;
                    dz -= fv.jaw * fp.jaw_open * 0.0025f;
                }
                else
                {
                    // Brows: vertical arch/furrow + inward glabella knit + subtle forward brow ridge protrusion on frown
                    const float brow_y =
                        fv.brow_inner_l * fp.brow_inner_l * 0.0068f +
                        fv.brow_inner_r * fp.brow_inner_r * 0.0068f +
                        fv.brow_outer_l * fp.brow_outer_l * 0.0072f +
                        fv.brow_outer_r * fp.brow_outer_r * 0.0072f;
                    dy += brow_y;
                    // Pull inner brows inward toward centerline (-side_sign) on knit/furrow
                    const float brow_in = (fv.brow_inner_l + fv.brow_inner_r);
                    dx -= fv.side_sign * brow_in * fp.brow_knit * 0.0042f;
                    dz += brow_in * fp.brow_knit * 0.0018f - max(0.0f, brow_y) * 0.14f;

                    // Cheeks: zygomatic lift & plump during warm smile
                    const float cheek_w = fv.cheek_l + fv.cheek_r;
                    dy += cheek_w * fp.cheek_raise * 0.0046f;
                    dz += cheek_w * fp.cheek_raise * 0.0028f;
                    dx += fv.side_sign * cheek_w * fp.cheek_raise * 0.0020f;

                    // Mouth corners: lift, widen outward, or narrow inward on rounded vowels ("oo"/"oh")
                    if (fv.mouth_corner_l > 0.0f)
                    {
                        const float sl = fp.smile_l;
                        dy += fv.mouth_corner_l * sl * 0.0078f;
                        dx -= fv.mouth_corner_l * (max(0.0f, sl) * 0.0056f - fp.lip_round * 0.0044f);
                        dz -= fv.mouth_corner_l * (max(0.0f, sl) * 0.0034f - fp.lip_round * 0.0022f);
                    }
                    if (fv.mouth_corner_r > 0.0f)
                    {
                        const float sr = fp.smile_r;
                        dy += fv.mouth_corner_r * sr * 0.0078f;
                        dx += fv.mouth_corner_r * (max(0.0f, sr) * 0.0056f - fp.lip_round * 0.0044f);
                        dz -= fv.mouth_corner_r * (max(0.0f, sr) * 0.0034f - fp.lip_round * 0.0022f);
                    }

                    // Upper & lower lips: gentle smile parting, firm lip press, rounded vowel protrusion, or surprised parting
                    if (fv.upper_lip > 0.0f)
                    {
                        dy += fv.upper_lip * (max(0.0f, avg_smile) * 0.0026f - fp.lip_press * 0.0015f + fp.jaw_open * 0.0016f);
                        dz += fv.upper_lip * (-fp.lip_press * 0.0016f + fp.jaw_open * 0.0012f + fp.lip_round * 0.0032f);
                    }
                    if (fv.lower_lip > 0.0f)
                    {
                        dy += fv.lower_lip * (max(0.0f, avg_smile) * 0.0005f + fp.lip_press * 0.0016f - fp.jaw_open * 0.0034f);
                        dz += fv.lower_lip * (-fp.lip_press * 0.0014f - fp.jaw_open * 0.0014f + fp.lip_round * 0.0030f);
                    }

                    // Jaw & chin drop on surprise, warm parted smile, and speech vowels
                    if (fv.jaw > 0.0f)
                    {
                        dy -= fv.jaw * fp.jaw_open * 0.0068f;
                        dz -= fv.jaw * fp.jaw_open * 0.0022f;
                    }

                    // Subtle nose/nostril flare on stern
                    if (fv.nose_flare > 0.0f)
                    {
                        dy += fv.nose_flare * fp.nose_scrunch * 0.0018f;
                        dx += fv.side_sign * fv.nose_flare * fp.nose_scrunch * 0.0016f;
                    }

                    // Dynamic anatomical wrinkle ridge displacement along facial surface normal (sub-millimeter 3D relief)
                    dz += fv.forehead_ridge   * w_forehead   * 0.00038f;
                    dz += fv.glabella_ridge   * w_glabella   * 0.00048f;
                    dz += fv.nasolabial_ridge * w_nasolabial * 0.00055f;
                }

                const float n_tilt_x = fv.is_teeth ? 0.0f : (
                    fv.glabella_slope   * w_glabella   * 0.34f +
                    fv.nasolabial_slope * w_nasolabial * 0.28f
                );
                const float n_tilt_y = fv.is_teeth ? 0.0f : (
                    (fv.cheek_l + fv.cheek_r) * fp.cheek_raise * 0.14f -
                    (fv.brow_inner_l + fv.brow_inner_r) * fp.brow_knit * 0.18f +
                    fv.forehead_slope   * w_forehead   * 0.28f +
                    fv.crows_feet_slope * w_crows_feet * 0.24f -
                    fv.nasolabial_slope * w_nasolabial * 0.14f * fv.side_sign
                );

                if (fabsf(dx) > 1e-6f || fabsf(dy) > 1e-6f || fabsf(dz) > 1e-6f || fabsf(n_tilt_x) > 1e-4f || fabsf(n_tilt_y) > 1e-4f)
                {
                    RHI_Vertex_PosTexNorTan& v = m_skinned_vertices[fv.vertex_index];
                    const Vector3 delta = (e_right * dx + e_up * dy + e_fwd * dz) * s;
                    v.pos[0] += delta.x;
                    v.pos[1] += delta.y;
                    v.pos[2] += delta.z;

                    // Dynamic wrinkle & muscle normal sculpting so 4K pores and specular highlights bend cleanly across live creases
                    if (!fv.is_teeth && (fabsf(n_tilt_x) > 1e-4f || fabsf(n_tilt_y) > 1e-4f))
                    {
                        v.set_normal((v.get_normal() + e_right * n_tilt_x + e_up * n_tilt_y).Normalized());
                    }
                }
            }
        }

        // 7. Live wind hair flutter on forehead bangs & outer hair silhouette (only when using legacy hair cards)
        if (!m_eye_state.hair_wind_vertices.empty() && !(m_strand_hair.IsBuilt() && m_strand_hair.IsEnabled()))
        {
            const Vector3 world_head = m_cached_world_matrix.GetTranslation() + Vector3(0.0f, 1.72f, 0.0f);
            const Vector3 wind_world = Environment::SampleWind(world_head, m_eye_state.clock);
            const Quaternion inv_rot = m_cached_world_matrix.GetRotation().Normalized().Conjugate();
            const Vector3 wind_local = inv_rot * wind_world;
            const float wind_speed   = wind_local.Length();
            if (wind_speed > 0.25f)
            {
                const Vector3 wind_dir = wind_local / wind_speed;
                const Vector3 wind_perp = Vector3::Cross(e_up, wind_dir).LengthSquared() > 1e-4f
                    ? Vector3::Cross(e_up, wind_dir).Normalized()
                    : e_right;
                const float strength = clamp((wind_speed - 0.25f) / 14.0f, 0.0f, 1.0f);
                const float base_amp = (0.0045f + 0.0110f * strength) * (m_eye_state.half_ipd / 0.0315f);
                const float freq     = 4.5f + wind_speed * 0.55f;

                for (const HairWindVertex& hv : m_eye_state.hair_wind_vertices)
                {
                    if (hv.vertex_index >= m_skinned_vertices.size())
                    {
                        continue;
                    }
                    const float gust   = 0.55f + 0.45f * sinf(m_eye_state.clock * (freq * 0.45f) + hv.phase * 0.35f);
                    const float ripple = sinf(m_eye_state.clock * freq + hv.phase);
                    const float lift   = 0.30f + 0.30f * cosf(m_eye_state.clock * (freq * 0.72f) + hv.phase * 0.6f);
                    const Vector3 disp =
                        wind_dir  * (base_amp * hv.sway_weight * gust) +
                        wind_perp * (base_amp * 0.42f * hv.sway_weight * ripple) +
                        e_up      * (base_amp * 0.28f * hv.sway_weight * lift);
                    RHI_Vertex_PosTexNorTan& v = m_skinned_vertices[hv.vertex_index];
                    v.pos[0] += disp.x;
                    v.pos[1] += disp.y;
                    v.pos[2] += disp.z;
                }
            }
        }
    }

    void Animator::StepStrandHair()
    {
        if (!m_mesh || !m_strand_hair.IsBuilt() || !m_strand_hair.IsEnabled())
        {
            return;
        }
        const int32_t head_joint = m_strand_hair.GetHeadJoint();
        if (head_joint < 0 || head_joint >= static_cast<int32_t>(m_global_matrices.size()))
        {
            return;
        }

        const Matrix& world_matrix = GetEntity() ? GetEntity()->GetMatrix() : m_cached_world_matrix;

        StrandHair::BrowExpressionPose brow_pose;
        if (m_eye_state.valid)
        {
            brow_pose.inner_l = m_eye_state.current_face.brow_inner_l;
            brow_pose.inner_r = m_eye_state.current_face.brow_inner_r;
            brow_pose.outer_l = m_eye_state.current_face.brow_outer_l;
            brow_pose.outer_r = m_eye_state.current_face.brow_outer_r;
            brow_pose.knit    = m_eye_state.current_face.brow_knit;
        }
        const Matrix head_world = m_global_matrices[head_joint] * world_matrix;
        // The face mesh is model-local, but the groom is rendered from a separate
        // head origin. At island distances rounding that origin can move a brow
        // through the skin. Bind to the translation the GPU will actually see.
        Matrix basis = world_matrix;
        basis.m30 = basis.m31 = basis.m32 = 0.f;
        const Vector3 origin = (head_world.GetTranslation() - world_matrix.GetTranslation()) * basis.Inverted();
        Matrix attachment = m_global_matrices[head_joint];
        attachment.m30 = origin.x;
        attachment.m31 = origin.y;
        attachment.m32 = origin.z;
        // Both skinning paths swap the published pose into the mesh.
        m_strand_hair.AttachFacialHair(m_mesh->GetVertices(), attachment);
        m_strand_hair.StepAndUpload(head_world, m_cloth_dt, brow_pose);
    }

    void Animator::Tick()
    {
        SP_PROFILE_CPU();
        if (ProgressTracker::IsLoading())
        {
            return;
        }

        const bool is_playing_mode = Engine::IsFlagSet(EngineMode::Playing);
        if (!is_playing_mode)
        {
            if (m_edit_pose_applied)
            {
                return;
            }
        }
        else
        {
            m_edit_pose_applied = false;
        }

        // paused pedestrians skip mesh resolve and bind work entirely
        if (!m_playing && !m_external_pose_active)
        {
            return;
        }

        Mesh* mesh = ResolveMesh();
        if (!mesh || !mesh->GetSkeleton())
        {
            return;
        }

        if (!m_bind_captured)
        {
            CaptureBindPose();
            if (!m_bind_captured)
            {
                return;
            }
        }

        const shared_ptr<Skeleton>& skeleton = mesh->GetSkeleton();
        if (!skeleton)
        {
            return;
        }

        m_cloth_dt = is_playing_mode ? static_cast<float>(Timer::GetDeltaTimeSec()) : 0.0f;

        if (m_external_pose_active)
        {
            if (!is_playing_mode || !batch_skinning || IsSkinDue(mesh))
            {
                SkinFromLocalPose(mesh, *skeleton, m_external_local_matrices);
                if (!is_playing_mode)
                {
                    m_edit_pose_applied = true;
                }
            }
            return;
        }

        if (!m_playing)
        {
            return;
        }

        if (m_clip_index < 0 || m_clip_index >= static_cast<int32_t>(mesh->GetAnimationClipCount()))
        {
            return;
        }

        const vector<AnimationClip>& clips = mesh->GetAnimationClips();
        const AnimationClip& clip = clips[m_clip_index];

        if (!m_joints_resolve_attempted)
        {
            ResolveJointEntities(*skeleton);
        }

        const float dt_real = is_playing_mode ? static_cast<float>(Timer::GetDeltaTimeSec()) : 0.0f;
        const float dt      = dt_real * m_speed;
        m_time += dt;

        if (!m_loop && clip.duration_seconds > 0.0f && m_time >= clip.duration_seconds)
        {
            m_time = clip.duration_seconds;
            m_playing = false;
        }
        else if (m_loop && clip.duration_seconds > 0.0f)
        {
            // wrap here, an unbounded clock loses float resolution and quantizes the sampled frame
            m_time = fmodf(m_time, clip.duration_seconds);
            if (m_time < 0.0f)
            {
                m_time += clip.duration_seconds;
            }
        }

        // Skip clip sampling, IK raycasts, and pose copies completely on frames when this
        // character is not due for skinning (unless an inertial transition is still decaying).
        const bool skin_due = !is_playing_mode || !batch_skinning || IsSkinDue(mesh);
        if (!skin_due && !m_inertializer.IsActive())
        {
            return;
        }

        // member scratch, a local vector would heap allocate the whole pose every frame
        vector<Matrix>& local_matrices = m_tick_locals;
        if (!animation_evaluate::SampleLocals(clip, *skeleton, m_time, local_matrices, m_loop))
        {
            return;
        }

        // the transition offset decays on top of the live clip, blend duration is wall clock so it
        // uses real dt, not the clip scaled one
        if (is_playing_mode)
        {
            m_inertializer.Apply(
                local_matrices,
                dt_real,
                max(0.01f, m_blend_duration * 0.25f)
            );
        }

        if (!skin_due)
        {
            return;
        }

        if (!m_hands_attach_attempted)
        {
            AttachHandsToArms();
        }

        // rotate the two buffers instead of moving, a move empties the target and the next assign
        // has to allocate the pose again
        m_anim_pose.swap(m_anim_pose_previous);
        m_anim_pose = local_matrices;

        bool run_foot_ik = is_playing_mode && m_foot_ik_enabled;
        // Match IsSkinDue during cinematic pre-roll. The player may have
        // already changed locations while the camera is still on the last shot.
        if (run_foot_ik && !(m_late_placement && World::GetActiveCameraOverride()))
        {
            if (Camera* camera = World::GetCamera())
            {
                run_foot_ik = Vector3::DistanceSquared(camera->GetEntity()->GetPosition(), GetEntity()->GetPosition()) <= 20.0f * 20.0f;
            }
        }
        if (run_foot_ik)
        {
            ApplyFootIk(*skeleton, local_matrices);
        }
        else if (m_foot_ik_root_previous_valid)
        {
            // Reacquire support after a jump, scripted interaction or cull.
            m_foot_ik_root_previous_valid = false;
            m_foot_ik_has_support = false;
            m_foot_ik_blend = 0.0f;
            m_foot_ik_pelvis_offset = 0.0f;
            m_foot_ik_l.has_smooth = m_foot_ik_r.has_smooth = false;
        }
        // A glance turns the upper back too, the hands stay on what they hold.
        ApplyLookAt(*skeleton, local_matrices, dt_real);
        ApplyLimbIk(*skeleton, local_matrices);
        m_last_local_matrices = local_matrices;
        const bool look_at_or_emotion_active =
            m_look_at_blend > 0.001f || m_look_at_target_weight > 0.001f ||
            fabsf(m_look_at_head_yaw) > 1e-4f || fabsf(m_look_at_head_pitch) > 1e-4f || fabsf(m_look_at_head_roll) > 1e-4f ||
            (m_emotion_name != "neutral" && m_emotion_intensity > 0.001f);
        const bool unmodified_clip = m_loop && !run_foot_ik && !m_inertializer.IsActive() && !look_at_or_emotion_active &&
            none_of(begin(m_limb_ik), end(m_limb_ik), [](const LimbIk& limb) { return limb.weight > 0.0f; });
        SkinFromLocalPose(mesh, *skeleton, local_matrices, unmodified_clip);
        if (!is_playing_mode)
        {
            m_edit_pose_applied = true;
        }
    }

    float Animator::GetFootIkGroundOffset()
    {
        if (!m_foot_ik_resolved)
        {
            if (!m_bind_captured)
            {
                CaptureBindPose();
            }

            Mesh* mesh = ResolveMesh();
            if (mesh && mesh->GetSkeleton())
            {
                ResolveFootIkJoints(*mesh->GetSkeleton());
            }
        }

        return m_foot_ik_ground_offset;
    }
}
