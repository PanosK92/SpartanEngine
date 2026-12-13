/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==================
#include "../math/Matrix.h"
#include "../math/Vector3.h"
#include "../rhi/RHI_Vertex.h"
#include <cstdint>
#include <memory>
#include <vector>
//=============================

namespace spartan
{
    class Entity;
    class Material;
    class Mesh;
    class Render;
    class RHI_Texture;

    struct StrandBrowExpressionPose
    {
        float inner_l = 0.0f;
        float inner_r = 0.0f;
        float outer_l = 0.0f;
        float outer_r = 0.0f;
        float knit    = 0.0f;
    };

    // High-performance strand-based hair & eyebrow groom system:
    // - Extracts root-to-tip curves from authored hair submeshes into ~400 XPBD guide strands + interpolated child strands
    // - Generates high-resolution individual 3D tapered eyebrow hairs following natural anatomical brow herringbone flow
    //   and deforming in lockstep with live facial expressions (Happy, Focused, Surprised, Stern, Skeptical)
    // - Builds a trig-free 64x64 octahedral head/forehead skin heightmap directly from the character's head skin mesh
    // - Simulates guide strands in parallel with unconditionally-stable critically-damped explicit-velocity XPBD
    // - Expands child strands in parallel directly in head-local space (zero per-vertex matrix transforms, hardware entity motion vectors)
    class StrandHair
    {
    public:
        static constexpr uint32_t k_nodes_per_strand = 6;
        static constexpr uint32_t k_nodes_per_brow   = 4;

        using BrowExpressionPose = StrandBrowExpressionPose;

        StrandHair() = default;
        ~StrandHair();

        bool BuildFromHairRenders(
            Entity* owner_entity,
            Mesh* source_mesh,
            const std::vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
            const std::vector<Render*>& hair_renders,
            const std::vector<Render*>& head_skin_renders,
            const std::vector<Render*>& eyebrow_renders,
            const std::vector<Render*>& beard_renders,
            const std::vector<Render*>& upper_lashes,
            const std::vector<Render*>& lower_lashes,
            int32_t head_joint,
            const math::Matrix& head_bind_global,
            const math::Vector3& head_center_bind,
            const math::Vector3& eye_mid_bind,
            const math::Vector3& eye_up_bind,
            const math::Vector3& eye_forward_bind,
            float face_scale
        );

        void AttachFacialHair(const std::vector<RHI_Vertex_PosTexNorTan>& vertices, const math::Matrix& head);
        void StepAndUpload(
            const math::Matrix& head_to_world,
            float delta_time,
            const BrowExpressionPose& brow_pose = {}
        );

        void ResetToRest(const math::Matrix& head_to_world);
        void Destroy();

        bool IsBuilt() const { return m_built; }
        bool IsEnabled() const { return m_enabled; }
        void SetEnabled(bool enabled);

        void SetGravityScale(float scale) { m_gravity_scale = scale < 0.0f ? 0.0f : (scale > 3.0f ? 3.0f : scale); }
        float GetGravityScale() const { return m_gravity_scale; }

        void SetWindResponse(float response) { m_wind_response = response < 0.0f ? 0.0f : (response > 3.0f ? 3.0f : response); }
        float GetWindResponse() const { return m_wind_response; }

        void SetStiffness(float stiffness) { m_stiffness = stiffness < 0.05f ? 0.05f : (stiffness > 1.0f ? 1.0f : stiffness); }
        float GetStiffness() const { return m_stiffness; }

        void SetWetness(float wetness);
        float GetWetness() const { return m_wetness; }

        void SetHairColor(const math::Vector3& linear_color);
        const math::Vector3& GetHairColor() const { return m_hair_color; }

        int32_t GetHeadJoint() const { return m_head_joint; }
        uint32_t GetGuideCount() const { return static_cast<uint32_t>(m_guides.size()); }
        uint32_t GetStrandCount() const { return static_cast<uint32_t>(m_strands.size()); }
        uint32_t GetBrowStrandCount() const { return static_cast<uint32_t>(m_brow_strands.size()); }

    private:
        static constexpr uint32_t k_skin_oct_res = 64;

        struct GuideStrand
        {
            math::Vector3 rest_head[k_nodes_per_strand];
            math::Vector3 pos[k_nodes_per_strand];
            math::Vector3 vel[k_nodes_per_strand];
            math::Vector3 rest_world[k_nodes_per_strand];
            math::Vector3 prev_rest_world[k_nodes_per_strand];
            math::Vector3 disp_head[k_nodes_per_strand];
            math::Vector3 pos_head[k_nodes_per_strand];
            float seg_len[k_nodes_per_strand - 1] = {};
            float total_length = 0.03f;
            float base_omega   = 18.0f;
            float wind_scale   = 1.0f;
            float phase_offset = 0.0f;
            bool  is_bang      = false;
            bool  is_outer     = false;
        };

        struct ChildStrand
        {
            math::Vector3 rest_head[k_nodes_per_strand];
            float    seg_len[k_nodes_per_strand - 1] = {};
            uint16_t guide_idx[2] = { 0, 0 };
            float    guide_w[2]   = { 1.0f, 0.0f };
            float    width_root   = 0.0015f;
            float    motion_limit = 1.0f;
            float    mobility     = 0.0f;
            float    clump_weight = 0.35f;
            uint8_t  melanin_col  = 0;
            uint8_t  is_flyaway   = 0;
            uint8_t  is_sideburn  = 0;
            uint8_t  is_fade      = 0;
        };

        struct BrowStrand
        {
            math::Vector3 rest_head[k_nodes_per_brow];
            math::Vector3 normal_head = math::Vector3::Forward;
            float width_root  = 0.00024f;
            float w_inner_l   = 0.0f;
            float w_inner_r   = 0.0f;
            float w_outer_l   = 0.0f;
            float w_outer_r   = 0.0f;
            float side_sign   = 0.0f;
            uint8_t melanin_col  = 0;
            uint8_t is_perimeter = 0;
        };

        struct HeadColliderSphere
        {
            math::Vector3 center_head = math::Vector3::Zero;
            float         radius      = 0.05f;
        };

        void  BuildHeadSkinHeightmap(
            Mesh* source_mesh,
            const std::vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
            const std::vector<Render*>& head_skin_renders,
            const math::Matrix& inv_head_bind,
            const math::Vector3& eye_mid_bind,
            const math::Vector3& eye_up_bind,
            float face_scale
        );
        void  BuildEyebrowStrands(
            Mesh* source_mesh,
            const std::vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
            const std::vector<Render*>& eyebrow_renders,
            const std::vector<Render*>& head_skin_renders,
            const math::Matrix& inv_head_bind,
            const math::Vector3& eye_mid_bind,
            const math::Vector3& eye_right_bind,
            const math::Vector3& eye_up_bind,
            const math::Vector3& eye_forward_bind,
            float face_scale
        );
        void  UpdateEyebrowRibbons(const math::Vector3& cam_head, const BrowExpressionPose& brow_pose);
        float SampleHeadSkinRadiusOct(float ax, float ay, float az) const;
        bool  PushOutOfHeadLocal(math::Vector3& p_head, float extra_margin, math::Vector3* out_normal_head = nullptr) const;
        void  CreateStrandMaterial();
        void  CreateDynamicMesh();
        void  CreateBrowDynamicMesh();
        void  SyncSourceHairVisibility();

        bool m_built           = false;
        bool m_enabled         = true;
        bool m_has_sim_state   = false;
        bool m_has_skin_map    = false;
        bool m_ribbons_dirty   = true;
        bool m_brow_dirty      = true;

        int32_t       m_head_joint          = -1;
        float         m_face_scale          = 1.0f;
        math::Vector3 m_head_center_local   = math::Vector3::Zero;
        math::Vector3 m_head_right_local    = math::Vector3::Right;
        math::Vector3 m_head_up_local       = math::Vector3::Up;
        math::Vector3 m_head_fwd_local      = math::Vector3::Forward;
        math::Vector3 m_rest_up_local       = math::Vector3::Up;
        math::Vector3 m_prev_head_pos_world = math::Vector3::Zero;
        math::Vector3 m_last_bounds_center  = math::Vector3::Zero;
        math::Vector3 m_last_cam_head       = math::Vector3::Zero;
        math::Vector3 m_last_brow_cam_head  = math::Vector3::Zero;
        BrowExpressionPose m_last_brow_pose = {};
        float         m_skin_max_radius     = 0.12f;

        // Simulation parameters
        float         m_gravity_scale = 1.0f;
        float         m_wind_response = 1.0f;
        float         m_stiffness     = 0.42f;
        float         m_wetness       = 0.0f;
        float         m_clock         = 0.0f;
        math::Vector3 m_hair_color    = math::Vector3(0.052f, 0.034f, 0.022f); // rich natural dark espresso (linear)

        // Trig-free 64x64 octahedral radial heightmap of the head/forehead skin surface in anatomical head space
        std::vector<float>              m_skin_radii;
        std::vector<HeadColliderSphere> m_neck_colliders;

        // Groom data (scalp hair + individual 3D eyebrow hairs)
        std::vector<GuideStrand> m_guides;
        std::vector<ChildStrand> m_strands;
        struct FaceAnchor
        {
            uint32_t vertex[3];
            float weight[3];
            math::Vector3 rest;
            math::Vector3 displacement = math::Vector3::Zero;
            math::Vector3 normal = math::Vector3::Forward;
        };
        std::vector<FaceAnchor> m_face_anchors;
        std::vector<BrowStrand>  m_brow_strands;
        std::vector<Entity*>     m_source_hair_entities;
        std::vector<Entity*>     m_source_brow_entities;

        // Live GPU ribbon mesh & material (attached to head_to_world transform)
        std::shared_ptr<Mesh>        m_strand_mesh;
        std::shared_ptr<Material>    m_strand_material;
        std::shared_ptr<RHI_Texture> m_strand_texture;
        Entity*                      m_strand_entity        = nullptr;
        Render*                      m_strand_render        = nullptr;
        uint32_t                     m_global_vertex_offset = 0;
        std::vector<RHI_Vertex_PosTexNorTan> m_vertices;

        // Dedicated lean GPU ribbon mesh for individual 3D eyebrows (0.00ms when expression steady!)
        std::shared_ptr<Mesh>        m_brow_mesh;
        std::shared_ptr<Material>    m_brow_material;
        std::shared_ptr<RHI_Texture> m_brow_texture;
        Entity*                      m_brow_entity          = nullptr;
        Render*                      m_brow_render          = nullptr;
        uint32_t                     m_brow_vertex_offset   = 0;
        std::vector<RHI_Vertex_PosTexNorTan> m_brow_vertices;
    };
}
