/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "RHI_PipelineState.h"
#include "RHI_Shader.h"
#include "RHI_SwapChain.h"
#include "RHI_Texture.h"
#include "RHI_Device.h"
#include "RHI_Pipeline.h"
#include "RHI_Compiler.h"
#include "../geometry/GeneratedCache.h"
//================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        uint64_t graphics_hash(const RHI_PipelineState& pso)
        {
            // Preserve empty MRT slots. The bound views, dimensions and slices can
            // change between draws without changing the pipeline's formats.
            uint64_t hash = generated_cache::HashBytes(pso.color_formats.data(), sizeof(pso.color_formats));
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(pso.depth_format));
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(pso.primitive_topology));
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(pso.rasterizer_mode));
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(pso.blend_mode));
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(pso.depth_mode));

#if defined(API_GRAPHICS_VULKAN)
            // Only Vulkan bakes the presence of a shading-rate attachment into its pipeline.
            hash = rhi_hash_combine(hash, pso.vrs_input_texture != nullptr);
#else
            // These backends preserve alpha for the ImGui compositor.
            const bool imgui = strcmp(pso.name, "imgui") == 0;
            hash = rhi_hash_combine(hash, imgui);
#endif
#if defined(API_GRAPHICS_D3D12) || defined(API_GRAPHICS_VULKAN)
            hash = rhi_hash_combine(hash, pso.is_multiview);
#endif
#if defined(API_GRAPHICS_METAL)
            // Metal's drawable may use a different native format from an offscreen texture.
            hash = rhi_hash_combine(hash, pso.render_target_swapchain != nullptr);
#elif defined(API_GRAPHICS_D3D12) || defined(API_GRAPHICS_WEBGPU)
            hash = rhi_hash_combine(hash, static_cast<uint64_t>(imgui ? RHI_CullMode::None : pso.cull_mode));
#endif
            for (const RHI_Shader* shader : pso.shaders)
            {
                if (shader)
                {
                    SP_ASSERT(shader->IsCompiled());
                    hash = rhi_hash_combine(hash, shader->GetHash());
                }
            }
            return hash;
        }

        RHI_Pipeline::CreateCallback g_pipeline_create_callback = nullptr;
    }

    void RHI_Pipeline::SetCreateCallback(CreateCallback callback)
    {
        g_pipeline_create_callback = callback;
    }

    RHI_Pipeline::RHI_Pipeline(RHI_PipelineState& pipeline_state, RHI_DescriptorSetLayout* descriptor_set_layout)
    {
        if (g_pipeline_create_callback && !pipeline_state.background)
        {
            g_pipeline_create_callback(pipeline_state);
        }

        struct Inputs
        {
            string name;
            array<shared_ptr<RHI_Shader>, static_cast<size_t>(RHI_Shader_Type::Max)> shaders;
        };
        auto inputs = make_shared<Inputs>();
        m_compilation_inputs = inputs;
        m_state = pipeline_state;
        inputs->name = pipeline_state.name;
        m_state.name = inputs->name.c_str();
        for (size_t i = 0; i < m_state.shaders.size(); ++i)
        {
            if (m_state.shaders[i])
            {
                inputs->shaders[i] = m_state.shaders[i]->CreateSnapshot();
                m_state.shaders[i] = inputs->shaders[i].get();
            }
        }
        auto compile_fn = [this, descriptor_set_layout]()
        {
            SP_LOG_INFO("Preparing PSO '%s'", m_state.name);
            const Stopwatch compile_timer;
            try
            {
                Create(m_state, descriptor_set_layout);
                if (m_rhi_resource)
                    SP_LOG_INFO("Prepared PSO '%s' in %.2f ms", m_state.name, compile_timer.GetElapsedTimeMs());
            }
            catch (const std::exception& error)
            {
                SP_LOG_ERROR("Pipeline '%s' compilation failed: %s", m_state.name, error.what());
            }
            m_ready.store(true, memory_order_release);
        };
        m_compile_task = pipeline_state.background
            ? RHI_Compiler::Pipelines().SubmitBackground(move(compile_fn))
            : RHI_Compiler::Pipelines().Submit(move(compile_fn));
    }

    RHI_PipelineState::RHI_PipelineState()
    {
        clear_color.fill(rhi_color_load);
        render_target_color_textures.fill(nullptr);
    }

    RHI_PipelineState::~RHI_PipelineState()
    {

    }

    void RHI_PipelineState::Prepare()
    {
        SP_ASSERT_MSG(name != nullptr, "Name your pipeline state");
        m_width  = 0;
        m_height = 0;

        // Compute and ray pipelines depend solely on their compiled programs.
        if (const RHI_Shader* compute = shaders[RHI_Shader_Type::Compute])
        {
            SP_ASSERT(IsCompute() && compute->IsCompiled());
            m_hash = compute->GetHash();
            return;
        }

        if (IsRayTracing())
        {
            const RHI_Shader* raygen = shaders[RHI_Shader_Type::RayGeneration];
            const RHI_Shader* miss   = shaders[RHI_Shader_Type::RayMiss];
            const RHI_Shader* hit    = shaders[RHI_Shader_Type::RayHit];
            SP_ASSERT_MSG(raygen && miss && hit && raygen->IsCompiled() && miss->IsCompiled() && hit->IsCompiled(),
                "Ray tracing requires ray generation, miss, and closest hit shaders");
            m_hash = rhi_hash_combine(rhi_hash_combine(raygen->GetHash(), miss->GetHash()), hit->GetHash());
            return;
        }

        SP_ASSERT_MSG(IsGraphics(), "Invalid pipeline shader stages");
        SP_ASSERT_MSG(!HasMeshShaders() || !shaders[RHI_Shader_Type::Vertex], "Mesh and vertex shaders cannot be combined");
        SP_ASSERT_MSG(!HasMeshShaders() || (!shaders[RHI_Shader_Type::Hull] && !shaders[RHI_Shader_Type::Domain]), "Mesh shaders cannot be combined with tessellation");

        if (depth_mode == RHI_DepthMode::Auto)
            depth_mode = render_target_depth_texture ? RHI_DepthMode::ReadWrite : RHI_DepthMode::Off;

        RHI_Texture* target = render_target_color_textures[0] ? render_target_color_textures[0] : render_target_depth_texture;
        SP_ASSERT_MSG(render_target_swapchain || target, "A render target is missing");
        m_width  = render_target_swapchain ? render_target_swapchain->GetWidth() : target->GetWidth();
        m_height = render_target_swapchain ? render_target_swapchain->GetHeight() : target->GetHeight();
        if (resolution_scale)
        {
            m_width  = RHI_Device::ScaleDimension(m_width);
            m_height = RHI_Device::ScaleDimension(m_height);
        }
        SP_ASSERT(m_width != 0 && m_height != 0);

        swapchain_format  = render_target_swapchain ? render_target_swapchain->GetFormat() : RHI_Format::Max;
        depth_format      = render_target_depth_texture ? render_target_depth_texture->GetFormat() : RHI_Format::Max;
        depth_has_stencil = render_target_depth_texture && render_target_depth_texture->IsStencilFormat();
#if defined(API_GRAPHICS_WEBGPU)
        CaptureWebGpuFormats();
#else
        for (uint32_t i = 0; i < rhi_max_render_target_count; ++i)
            color_formats[i] = render_target_color_textures[i] ? render_target_color_textures[i]->GetFormat() : RHI_Format::Max;
        if (render_target_swapchain)
            color_formats[0] = swapchain_format;
#endif
        m_hash = graphics_hash(*this);
    }

    void RHI_PipelineState::SetColorTargets(
        RHI_Texture* t0,
        RHI_Texture* t1,
        RHI_Texture* t2,
        RHI_Texture* t3,
        RHI_Texture* t4,
        RHI_Texture* t5,
        RHI_Texture* t6,
        RHI_Texture* t7
    )
    {
        render_target_swapchain      = nullptr;
        render_target_color_textures = { t0, t1, t2, t3, t4, t5, t6, t7 };
    }

    void RHI_PipelineState::SetDepthTarget(RHI_Texture* texture)
    {
        render_target_depth_texture = texture;
    }

    bool RHI_PipelineState::HasClearValues() const
    {
        if (clear_depth != rhi_depth_load && clear_depth != rhi_depth_dont_care)
        {
            return true;
        }

        if (clear_stencil != rhi_stencil_load && clear_stencil != rhi_stencil_dont_care)
        {
            return true;
        }

        for (const Color& color : clear_color)
        {
            if (color != rhi_color_load && color != rhi_color_dont_care)
            {
                return true;
            }
        }

        return false;
    }

    bool RHI_PipelineState::IsGraphics() const
    {
        return (HasShader(RHI_Shader_Type::Vertex) || HasShader(RHI_Shader_Type::Hull) || HasShader(RHI_Shader_Type::Domain) || HasShader(RHI_Shader_Type::Pixel) || HasShader(RHI_Shader_Type::MeshShader)) &&
               !HasShader(RHI_Shader_Type::Compute) &&
               !HasShader(RHI_Shader_Type::RayGeneration) &&
               !HasShader(RHI_Shader_Type::RayMiss) &&
               !HasShader(RHI_Shader_Type::RayHit);
    }
    
    bool RHI_PipelineState::IsCompute() const
    {
        return HasShader(RHI_Shader_Type::Compute) &&
               !HasShader(RHI_Shader_Type::Vertex) &&
               !HasShader(RHI_Shader_Type::Hull) &&
               !HasShader(RHI_Shader_Type::Domain) &&
               !HasShader(RHI_Shader_Type::Pixel) &&
               !HasShader(RHI_Shader_Type::MeshShader) &&
               !HasShader(RHI_Shader_Type::RayGeneration) &&
               !HasShader(RHI_Shader_Type::RayMiss) &&
               !HasShader(RHI_Shader_Type::RayHit);
    }
    
    bool RHI_PipelineState::IsRayTracing() const
    {
        return (HasShader(RHI_Shader_Type::RayGeneration) || HasShader(RHI_Shader_Type::RayMiss) || HasShader(RHI_Shader_Type::RayHit)) &&
               !HasShader(RHI_Shader_Type::Vertex) &&
               !HasShader(RHI_Shader_Type::Hull) &&
               !HasShader(RHI_Shader_Type::Domain) &&
               !HasShader(RHI_Shader_Type::Pixel) &&
               !HasShader(RHI_Shader_Type::MeshShader) &&
               !HasShader(RHI_Shader_Type::Compute);
    }

    bool RHI_PipelineState::HasMeshShaders() const
    {
        return HasShader(RHI_Shader_Type::MeshShader);
    }

    bool RHI_PipelineState::HasTessellation()
    {
        return HasShader(RHI_Shader_Type::Hull) && HasShader(RHI_Shader_Type::Domain);
    }

    bool RHI_PipelineState::HasShader(const RHI_Shader_Type shader_stage) const
    {
        return shaders[static_cast<uint32_t>(shader_stage)] != nullptr;
    }
}
