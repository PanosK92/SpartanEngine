/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include "RHI_Definitions.h"
#include <array>
//==========================

namespace spartan
{
    class RHI_PipelineState
    {
    public:
        RHI_PipelineState();
        ~RHI_PipelineState();

        void Prepare();
        bool HasClearValues() const;
        uint64_t GetHash() const   { return m_hash; }
        uint32_t GetWidth() const  { return m_width; }
        uint32_t GetHeight() const { return m_height; }
        bool IsGraphics() const;
        bool IsCompute() const;
        bool IsRayTracing() const;
        bool HasTessellation();
        bool HasMeshShaders() const;
        void SetColorTargets(
            RHI_Texture* t0,
            RHI_Texture* t1 = nullptr,
            RHI_Texture* t2 = nullptr,
            RHI_Texture* t3 = nullptr,
            RHI_Texture* t4 = nullptr,
            RHI_Texture* t5 = nullptr,
            RHI_Texture* t6 = nullptr,
            RHI_Texture* t7 = nullptr
        );
        void SetDepthTarget(RHI_Texture* texture);

        //= STATE =========================================================================
        RHI_RasterizerMode rasterizer_mode         = RHI_RasterizerMode::Solid;
        RHI_BlendMode blend_mode                   = RHI_BlendMode::Off;
        RHI_DepthMode depth_mode                   = RHI_DepthMode::Auto;
        RHI_SwapChain* render_target_swapchain     = nullptr;
        RHI_PrimitiveTopology primitive_topology   = RHI_PrimitiveTopology::TriangleList;
        RHI_Texture* render_target_depth_texture   = nullptr;
        RHI_Texture* vrs_input_texture             = nullptr;
        bool is_multiview                          = false;
        // d3d12 has no dynamic cull state, so cull mode is baked into the pso and varied via pipeline variants,
        // vulkan keeps it dynamic and ignores this field, the renderer drives it through RHI_CommandList::SetCullMode
        RHI_CullMode cull_mode                     = RHI_CullMode::Back;
        std::array<RHI_Shader*, static_cast<uint32_t>(RHI_Shader_Type::Max)> shaders = {};
        std::array<RHI_Texture*, rhi_max_render_target_count> render_target_color_textures;
        //=================================================================================

        // Captured by Prepare: pipeline workers never dereference live render targets.
#if defined(API_GRAPHICS_WEBGPU)
        std::array<uint32_t, rhi_max_render_target_count> color_formats = {}; // native formats after storage widening
#else
        std::array<RHI_Format, rhi_max_render_target_count> color_formats = {};
#endif
        RHI_Format swapchain_format = RHI_Format::Max;
        RHI_Format depth_format = RHI_Format::Max;
        bool depth_has_stencil = false;

        // dynamic properties, changing these will not create a new PSO
        uint32_t render_target_array_index = 0;
        bool resolution_scale       = false;
        bool use_standard_resources = true;
        bool background             = false; // schedules PSO compilation on the low-priority background queue
        float clear_depth          = rhi_depth_load;
        uint32_t clear_stencil     = rhi_stencil_load;
        std::array<Color, rhi_max_render_target_count> clear_color;
        const char* name       = nullptr; // used by the validation layer

    private:
        bool HasShader(const RHI_Shader_Type shader_stage) const;
#if defined(API_GRAPHICS_WEBGPU)
        void CaptureWebGpuFormats();
#endif

        uint32_t m_width  = 0;
        uint32_t m_height = 0;
        uint64_t m_hash   = 0;
    };
}
