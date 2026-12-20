/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ======================
#include "pch.h"
#include "../pipeline.h"
#include "../device.h"
#include "../shader.h"
#include "../input_layout.h"
#include "internal.h"
//=================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        metal_shader::Shader* get_shader(const RHI_PipelineState& state, const RHI_Shader_Type type)
        {
            RHI_Shader* shader = state.shaders[type];
            return shader ? static_cast<metal_shader::Shader*>(shader->GetRhiResource()) : nullptr;
        }

        MTL::VertexFormat to_vertex_format(const RHI_Format format)
        {
            switch (format)
            {
                case RHI_Format::R32_Uint:           return MTL::VertexFormatUInt;
                case RHI_Format::R32G32_Float:       return MTL::VertexFormatFloat2;
                case RHI_Format::R32G32B32_Float:    return MTL::VertexFormatFloat3;
                case RHI_Format::R32G32B32A32_Float: return MTL::VertexFormatFloat4;
                case RHI_Format::R8G8B8A8_Unorm:     return MTL::VertexFormatUChar4Normalized;
                default:                             return MTL::VertexFormatInvalid;
            }
        }

        // the input layout says where each semantic lives in the vertex, the shader says which attribute reads it
        MTL::VertexDescriptor* create_vertex_descriptor(RHI_Shader* shader_vertex, const metal_shader::Shader* shader)
        {
            if (shader->vertex_inputs.empty())
                return nullptr;

            RHI_InputLayout* input_layout     = shader_vertex->GetInputLayout().get();
            MTL::VertexDescriptor* descriptor = MTL::VertexDescriptor::alloc()->init();
            bool uses_vertex_buffer           = false;
            bool uses_zero_buffer             = false;
            for (const metal_shader::VertexInput& input : shader->vertex_inputs)
            {
                const VertexAttribute* match = nullptr;
                if (input_layout)
                {
                    for (const VertexAttribute& attribute : input_layout->GetAttributeDescriptions())
                    {
                        string semantic = attribute.name + "0";
                        for (char& c : semantic)
                        {
                            c = static_cast<char>(tolower(c));
                        }

                        if (input.semantic == semantic)
                        {
                            match = &attribute;
                        }
                    }
                }

                MTL::VertexAttributeDescriptor* attribute_descriptor = descriptor->attributes()->object(metal_bindings::index_stage_in_offset + input.attribute);
                attribute_descriptor->setFormat(match ? to_vertex_format(match->format) : MTL::VertexFormatUInt);
                attribute_descriptor->setOffset(match ? match->offset : 0);
                attribute_descriptor->setBufferIndex(match ? metal_bindings::index_vertex_buffer : metal_bindings::index_vertex_zero);
                uses_vertex_buffer |= match != nullptr;
                uses_zero_buffer   |= match == nullptr;
            }

            if (uses_vertex_buffer)
            {
                descriptor->layouts()->object(metal_bindings::index_vertex_buffer)->setStride(input_layout->GetVertexSize());
                descriptor->layouts()->object(metal_bindings::index_vertex_buffer)->setStepFunction(MTL::VertexStepFunctionPerVertex);
            }
            if (uses_zero_buffer)
            {
                descriptor->layouts()->object(metal_bindings::index_vertex_zero)->setStride(sizeof(uint32_t));
                descriptor->layouts()->object(metal_bindings::index_vertex_zero)->setStepFunction(MTL::VertexStepFunctionConstant);
                descriptor->layouts()->object(metal_bindings::index_vertex_zero)->setStepRate(0);
            }
            return descriptor;
        }

        MTL::DepthStencilState* create_depth_stencil_state(const RHI_DepthMode mode)
        {
            const RHI_DepthDesc depth               = rhi_depth_desc(mode);
            MTL::DepthStencilDescriptor* descriptor = MTL::DepthStencilDescriptor::alloc()->init();
            if (depth.test_enabled)
            {
                descriptor->setDepthCompareFunction(metal_comparison_function[static_cast<uint32_t>(depth.compare)]);
            }
            descriptor->setDepthWriteEnabled(depth.write_enabled);

            MTL::DepthStencilState* depth_stencil_state = RHI_Context::device->newDepthStencilState(descriptor);
            descriptor->release();
            return depth_stencil_state;
        }

        metal_pipeline::Pipeline* create_compute_pipeline(const RHI_PipelineState& state)
        {
            metal_shader::Shader* shader = get_shader(state, RHI_Shader_Type::Compute);
            if (!shader)
                return nullptr;

            NS::Error* error                   = nullptr;
            metal_pipeline::Pipeline* pipeline = new metal_pipeline::Pipeline();
            pipeline->compute                  = RHI_Context::device->newComputePipelineState(shader->function, &error);
            pipeline->threadgroup_size         = shader->threadgroup_size;
            if (!pipeline->compute)
            {
                SP_LOG_ERROR("Failed to create compute pipeline '%s': %s", state.name, error ? error->localizedDescription()->utf8String() : "unknown error");
                metal_pipeline::Destroy(pipeline);
                return nullptr;
            }

            // The Split RC kernels exchange all 32 directional lanes in one SIMD group.
            if (state.name && strncmp(state.name, "split_rc_", 9) == 0 && pipeline->compute->threadExecutionWidth() != 32)
            {
                SP_LOG_ERROR("Split RC requires a 32-lane Metal SIMD group");
                metal_pipeline::Destroy(pipeline);
                return nullptr;
            }

            return pipeline;
        }

        // imgui leaves alpha alone so the cleared alpha survives compositing, see pipeline.cpp
        bool is_imgui(const RHI_PipelineState& state)
        {
            return state.name && strcmp(state.name, "imgui") == 0;
        }

        bool uses_dual_source_blending(const RHI_PipelineState& state)
        {
            const RHI_BlendDesc blend = rhi_blend_desc(state.blend_mode);
            if (!blend.enabled)
            {
                return false;
            }

            auto is_dual_source = [](const RHI_Blend factor)
            {
                return factor == RHI_Blend::Src1_Color || factor == RHI_Blend::Inv_Src1_Color || factor == RHI_Blend::Src1_Alpha || factor == RHI_Blend::Inv_Src1_Alpha;
            };

            return is_dual_source(blend.src_color) || is_dual_source(blend.dst_color) || is_dual_source(blend.src_alpha) || is_dual_source(blend.dst_alpha);
        }

        // the shader converter leaves dual source blending to a function constant it reads at pipeline creation,
        // without it a pixel shader's SV_Target1 is not routed to color(0) index(1) and the pipeline is rejected
        // returns a retained function the caller releases, or null when the pipeline can't be built
        MTL::Function* create_fragment_function(metal_shader::Shader* shader_pixel, const RHI_PipelineState& state)
        {
            if (!shader_pixel || !shader_pixel->function)
            {
                return nullptr;
            }

            if (!uses_dual_source_blending(state) || !shader_pixel->library)
            {
                return shader_pixel->function->retain();
            }

            const bool enabled                       = true;
            MTL::FunctionConstantValues* constants   = MTL::FunctionConstantValues::alloc()->init();
            NS::String* constant_name                = metal_utility::ns_string("dualSourceBlendingEnabled");
            constants->setConstantValue(&enabled, MTL::DataTypeBool, constant_name);
            constant_name->release();

            NS::Error* error         = nullptr;
            MTL::Function* function  = shader_pixel->library->newFunction(shader_pixel->function->name(), constants, &error);
            constants->release();
            if (!function)
            {
                // metal aborts on a dual source pipeline whose fragment function doesn't write index 1, so no pipeline is made
                SP_LOG_ERROR("Failed to specialize the fragment function of '%s' for dual source blending: %s", state.name,
                    error ? error->localizedDescription()->utf8String() : "unknown error");
                return nullptr;
            }

            return function;
        }

        // vertex and mesh pipeline descriptors describe their attachments the same way
        template<typename T>
        void set_attachments(T* descriptor, const RHI_PipelineState& state)
        {
            const MTL::ColorWriteMask base_mask = is_imgui(state) ? MTL::ColorWriteMaskRed | MTL::ColorWriteMaskGreen | MTL::ColorWriteMaskBlue : MTL::ColorWriteMaskAll;
            auto set_color_attachment           = [&](const uint32_t index, const MTL::PixelFormat format)
            {
                const RHI_BlendDesc blend = rhi_blend_desc(state.blend_mode, index);
                MTL::ColorWriteMask mask  = MTL::ColorWriteMaskNone;
                if (blend.write_mask & 0x1u) mask |= MTL::ColorWriteMaskRed;
                if (blend.write_mask & 0x2u) mask |= MTL::ColorWriteMaskGreen;
                if (blend.write_mask & 0x4u) mask |= MTL::ColorWriteMaskBlue;
                if (blend.write_mask & 0x8u) mask |= MTL::ColorWriteMaskAlpha;

                MTL::RenderPipelineColorAttachmentDescriptor* attachment = descriptor->colorAttachments()->object(index);
                attachment->setPixelFormat(format);
                attachment->setWriteMask(base_mask & mask);
                if (blend.enabled)
                {
                    attachment->setBlendingEnabled(true);
                    attachment->setSourceRGBBlendFactor(metal_blend_factor[static_cast<uint32_t>(blend.src_color)]);
                    attachment->setDestinationRGBBlendFactor(metal_blend_factor[static_cast<uint32_t>(blend.dst_color)]);
                    attachment->setRgbBlendOperation(metal_blend_operation[static_cast<uint32_t>(blend.op_color)]);
                    attachment->setSourceAlphaBlendFactor(metal_blend_factor[static_cast<uint32_t>(blend.src_alpha)]);
                    attachment->setDestinationAlphaBlendFactor(metal_blend_factor[static_cast<uint32_t>(blend.dst_alpha)]);
                    attachment->setAlphaBlendOperation(metal_blend_operation[static_cast<uint32_t>(blend.op_alpha)]);
                }
            };

            if (state.render_target_swapchain)
            {
                set_color_attachment(0, metal_swapchain::layer_format(state.swapchain_format));
            }
            else
            {
                for (uint32_t i = 0; i < rhi_max_render_target_count; i++)
                {
                    if (state.render_target_color_textures[i])
                    {
                        set_color_attachment(i, metal_utility::to_pixel_format(state.color_formats[i]));
                    }
                }
            }

            if (state.render_target_depth_texture)
            {
                const MTL::PixelFormat format = metal_utility::to_pixel_format(state.depth_format);
                descriptor->setDepthAttachmentPixelFormat(format);
                if (state.depth_has_stencil)
                {
                    descriptor->setStencilAttachmentPixelFormat(format);
                }
            }

            metal_utility::set_label(descriptor, state.name);
        }

        MTL::RenderPipelineState* create_vertex_render_state(const RHI_PipelineState& state, NS::Error** error)
        {
            metal_shader::Shader* shader_vertex = get_shader(state, RHI_Shader_Type::Vertex);
            metal_shader::Shader* shader_pixel  = get_shader(state, RHI_Shader_Type::Pixel);
            if (!shader_vertex)
                return nullptr;

            MTL::Function* fragment_function = create_fragment_function(shader_pixel, state);
            if (shader_pixel && !fragment_function)
            {
                return nullptr;
            }

            MTL::RenderPipelineDescriptor* descriptor = MTL::RenderPipelineDescriptor::alloc()->init();
            descriptor->setVertexFunction(shader_vertex->function);
            descriptor->setFragmentFunction(fragment_function);
            if (fragment_function)
            {
                fragment_function->release();
            }
            descriptor->setInputPrimitiveTopology(state.primitive_topology == RHI_PrimitiveTopology::LineList ? MTL::PrimitiveTopologyClassLine :
                                                  state.primitive_topology == RHI_PrimitiveTopology::PointList ? MTL::PrimitiveTopologyClassPoint : MTL::PrimitiveTopologyClassTriangle);

            if (MTL::VertexDescriptor* vertex_descriptor = create_vertex_descriptor(state.shaders[RHI_Shader_Type::Vertex], shader_vertex))
            {
                descriptor->setVertexDescriptor(vertex_descriptor);
                vertex_descriptor->release();
            }

            set_attachments(descriptor, state);
            MTL::RenderPipelineState* render_state = RHI_Context::device->newRenderPipelineState(descriptor, error);
            descriptor->release();
            return render_state;
        }

        // hlsl mesh shaders without an amplification stage become metal mesh functions with no object stage
        MTL::RenderPipelineState* create_mesh_render_state(const RHI_PipelineState& state, NS::Error** error)
        {
            metal_shader::Shader* shader_mesh  = get_shader(state, RHI_Shader_Type::MeshShader);
            metal_shader::Shader* shader_pixel = get_shader(state, RHI_Shader_Type::Pixel);
            if (!shader_mesh)
                return nullptr;

            MTL::Function* fragment_function = create_fragment_function(shader_pixel, state);
            if (shader_pixel && !fragment_function)
            {
                return nullptr;
            }

            MTL::MeshRenderPipelineDescriptor* descriptor = MTL::MeshRenderPipelineDescriptor::alloc()->init();
            descriptor->setMeshFunction(shader_mesh->function);
            descriptor->setFragmentFunction(fragment_function);
            if (fragment_function)
            {
                fragment_function->release();
            }

            set_attachments(descriptor, state);
            MTL::RenderPipelineState* render_state = RHI_Context::device->newRenderPipelineState(descriptor, MTL::PipelineOptionNone, nullptr, error);
            descriptor->release();
            return render_state;
        }

        metal_pipeline::Pipeline* create_graphics_pipeline(const RHI_PipelineState& state)
        {
            if (state.shaders[RHI_Shader_Type::Hull] || state.shaders[RHI_Shader_Type::Domain])
            {
                SP_LOG_WARNING("Pipeline '%s' needs tessellation stages, which the metal backend doesn't support yet", state.name);
                return nullptr;
            }

            NS::Error* error                   = nullptr;
            const bool is_mesh                 = state.HasMeshShaders();
            metal_pipeline::Pipeline* pipeline = new metal_pipeline::Pipeline();
            pipeline->render                   = is_mesh ? create_mesh_render_state(state, &error) : create_vertex_render_state(state, &error);
            if (!pipeline->render)
            {
                SP_LOG_ERROR("Failed to create graphics pipeline '%s': %s", state.name, error ? error->localizedDescription()->utf8String() : "unknown error");
                metal_pipeline::Destroy(pipeline);
                return nullptr;
            }

            pipeline->depth_stencil  = create_depth_stencil_state(state.depth_mode);
            pipeline->primitive_type = metal_primitive_topology[static_cast<uint32_t>(state.primitive_topology)];
            pipeline->cull_none      = is_imgui(state);
            if (is_mesh)
            {
                pipeline->threadgroup_size = get_shader(state, RHI_Shader_Type::MeshShader)->threadgroup_size;
            }

            const RHI_RasterizerDesc rasterizer = rhi_rasterizer_desc(state.rasterizer_mode);
            pipeline->fill_mode                 = metal_polygon_mode[static_cast<uint32_t>(rasterizer.polygon_mode)];
            pipeline->depth_clip_mode           = rasterizer.depth_clip ? MTL::DepthClipModeClip : MTL::DepthClipModeClamp;
            pipeline->depth_bias                = 0.0f;
            pipeline->depth_bias_slope          = 0.0f;
            pipeline->depth_bias_clamp          = 0.0f;

            return pipeline;
        }

        // the ray generation kernel calls miss and hit shaders through a visible function table, slot 0 stays empty
        // because the converter reads a zero handle as no shader, the shader table names the slots per record
        metal_pipeline::Pipeline* create_ray_tracing_pipeline(const RHI_PipelineState& state)
        {
            metal_shader::Shader* shader_ray_generation = get_shader(state, RHI_Shader_Type::RayGeneration);
            metal_shader::Shader* shader_miss           = get_shader(state, RHI_Shader_Type::RayMiss);
            metal_shader::Shader* shader_hit            = get_shader(state, RHI_Shader_Type::RayHit);
            if (!shader_ray_generation)
                return nullptr;

            NS::Object* functions[2] = {};
            uint32_t function_count  = 0;
            if (shader_miss)
            {
                functions[function_count++] = shader_miss->function;
            }

            if (shader_hit)
            {
                functions[function_count++] = shader_hit->function;
            }

            NS::Array* function_array                  = NS::Array::alloc()->init(functions, function_count);
            MTL::LinkedFunctions* linked               = MTL::LinkedFunctions::alloc()->init();
            MTL::ComputePipelineDescriptor* descriptor = MTL::ComputePipelineDescriptor::alloc()->init();
            linked->setFunctions(function_array);
            descriptor->setComputeFunction(shader_ray_generation->function);
            descriptor->setLinkedFunctions(linked);
            metal_utility::set_label(descriptor, state.name);

            NS::Error* error                   = nullptr;
            metal_pipeline::Pipeline* pipeline = new metal_pipeline::Pipeline();
            pipeline->compute                  = RHI_Context::device->newComputePipelineState(descriptor, MTL::PipelineOptionNone, nullptr, &error);
            pipeline->threadgroup_size         = MTL::Size(8, 8, 1);
            descriptor->release();
            linked->release();
            function_array->release();
            if (!pipeline->compute)
            {
                SP_LOG_ERROR("Failed to create ray tracing pipeline '%s': %s", state.name, error ? error->localizedDescription()->utf8String() : "unknown error");
                metal_pipeline::Destroy(pipeline);
                return nullptr;
            }

            const uint64_t slot_miss = 1;
            const uint64_t slot_hit  = 2;
            MTL::VisibleFunctionTableDescriptor* function_table_descriptor = MTL::VisibleFunctionTableDescriptor::alloc()->init();
            function_table_descriptor->setFunctionCount(3);
            pipeline->function_table = pipeline->compute->newVisibleFunctionTable(function_table_descriptor);
            function_table_descriptor->release();
            SP_ASSERT_MSG(pipeline->function_table != nullptr, "Failed to create a visible function table");
            if (shader_miss)
            {
                pipeline->function_table->setFunction(pipeline->compute->functionHandle(shader_miss->function), slot_miss);
            }

            if (shader_hit)
            {
                pipeline->function_table->setFunction(pipeline->compute->functionHandle(shader_hit->function), slot_hit);
            }
            metal_residency::Add(metal_residency::Group::Static, pipeline->function_table);

            metal_pipeline::ShaderRecord records[3] = {};
            records[1].shader_handle                = shader_miss ? slot_miss : 0;
            records[2].shader_handle                = shader_hit ? slot_hit : 0;
            pipeline->shader_table                  = RHI_Context::device->newBuffer(records, sizeof(records), MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked);
            SP_ASSERT_MSG(pipeline->shader_table != nullptr, "Failed to create a shader table");
            metal_utility::set_label(pipeline->shader_table, "shader_table");
            metal_residency::Add(metal_residency::Group::Static, pipeline->shader_table);

            return pipeline;
        }
    }

    void metal_pipeline::Destroy(void* resource)
    {
        Pipeline* pipeline = static_cast<Pipeline*>(resource);
        if (pipeline->render)
        {
            pipeline->render->release();
        }

        if (pipeline->compute)
        {
            pipeline->compute->release();
        }

        if (pipeline->depth_stencil)
        {
            pipeline->depth_stencil->release();
        }

        if (pipeline->function_table)
        {
            metal_residency::Remove(pipeline->function_table);
            pipeline->function_table->release();
        }

        if (pipeline->shader_table)
        {
            metal_residency::Remove(pipeline->shader_table);
            pipeline->shader_table->release();
        }

        delete pipeline;
    }

    void RHI_Pipeline::Create(RHI_PipelineState& pipeline_state, RHI_DescriptorSetLayout* descriptor_set_layout)
    {
        m_state = pipeline_state;

        if (pipeline_state.IsCompute())
        {
            m_rhi_resource = create_compute_pipeline(m_state);
        }
        else if (pipeline_state.IsGraphics())
        {
            m_rhi_resource = create_graphics_pipeline(m_state);
        }
        else if (pipeline_state.IsRayTracing())
        {
            m_rhi_resource = create_ray_tracing_pipeline(m_state);
        }
    }

    RHI_Pipeline::~RHI_Pipeline()
    {
        if (m_compile_task.valid())
        {
            m_compile_task.wait();
        }

        if (m_rhi_resource)
        {
            RHI_Device::DeletionQueueAdd(RHI_Resource_Type::Pipeline, m_rhi_resource);
            m_rhi_resource = nullptr;
        }
    }
}
