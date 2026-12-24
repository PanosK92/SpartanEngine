/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =============================
#include "pch.h"
#include "../vendor_technology.h"
#include "../command_list.h"
#include "../device.h"
#include "../texture.h"
#include "../../rendering/renderer.h"
#include "../../rendering/resources/buffers.h"
#include "internal.h"
#include <MetalFX/MetalFX.hpp>
//========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace metalfx
    {
        // The Metal 4 denoiser can abort in MPSGraph at common input sizes.
        // Keep the ordinary scaler on Metal 4 wherever the API is usable.
        MTL::CommandQueue* fx_queue         = nullptr;
        MTLFX::TemporalScalerBase* scaler   = nullptr;
        MTL4::Compiler* compiler            = nullptr;
        MTL::Fence* fence                   = nullptr;
        MTL::Buffer* fence_work             = nullptr;
        Cb_Frame* cb_frame             = nullptr;
        uint32_t render_width          = 0;       // scaled, what was rendered this frame
        uint32_t render_height         = 0;
        uint32_t render_max_width      = 0;       // the render targets, the scaler is created for them
        uint32_t render_max_height     = 0;
        uint32_t output_width          = 0;
        uint32_t output_height         = 0;
        bool reset_history             = true;
        atomic<bool> create_failed     = false;   // not retried until the resolution changes

        MTLFX::TemporalDenoisedScaler* denoiser = nullptr;
        array<MTL::Texture*, 3> cropped = {};
        atomic<bool> denoise_failed = false;
        bool denoise_reset = true;
        uint32_t last_frame = 0;

        void denoiser_destroy()
        {
            if (denoiser)
            {
                denoiser->release();
                denoiser = nullptr;
            }
            for (auto& texture : cropped)
            {
                if (texture)
                {
                    metal_residency::Remove(texture);
                    texture->release();
                    texture = nullptr;
                }
            }
            denoise_reset = true;
        }

        simd_float4x4 to_metal(const Matrix& matrix)
        {
            // Spartan multiplies row vectors, MetalFX multiplies column vectors.
            simd_float4x4 result;
            memcpy(&result, matrix.Data(), sizeof(result));
            return simd_transpose(result);
        }

        void finish_pass(metal_encoder::State& state, atomic<bool>* failed)
        {
            state.external->encodeSignalEvent(state.external_event, state.external_value);
            // A failed command buffer can skip its signal. Unblock the waiting queue
            // and use the next available scaler on the next frame.
            auto* event = state.external_event->retain();
            const uint64_t value = state.external_value;
            state.external->addCompletedHandler([event, value, failed](MTL::CommandBuffer* buffer)
            {
                if (NS::Error* error = buffer->error())
                {
                    failed->store(true);
                    if (event->signaledValue() < value)
                        event->setSignaledValue(value);
                    SP_LOG_ERROR("MetalFX command buffer failed: %s", error->localizedDescription()->utf8String());
                }
                event->release();
            });
        }

        void scaler_destroy()
        {
            if (scaler)
            {
                scaler->release();
                scaler = nullptr;
            }
        }

        bool has_usage(const char* name, MTL::Texture* texture, const MTL::TextureUsage usage)
        {
            if ((texture->usage() & usage) == usage)
            {
                return true;
            }

            SP_LOG_ERROR("MetalFX: the %s texture lacks usage %llu (has %llu)", name, static_cast<uint64_t>(usage), static_cast<uint64_t>(texture->usage()));
            return false;
        }

        void scaler_create(MTL::Texture* color, MTL::Texture* depth, MTL::Texture* motion, MTL::Texture* output)
        {
            scaler_destroy();
            reset_history = true;

            // the resolution scale shrinks the rendered content inside the render targets, so the scale isn't fixed
            MTLFX::TemporalScalerDescriptor* descriptor = MTLFX::TemporalScalerDescriptor::alloc()->init();
            descriptor->setColorTextureFormat(color->pixelFormat());
            descriptor->setDepthTextureFormat(depth->pixelFormat());
            descriptor->setMotionTextureFormat(motion->pixelFormat());
            descriptor->setOutputTextureFormat(output->pixelFormat());
            descriptor->setInputWidth(render_max_width);
            descriptor->setInputHeight(render_max_height);
            descriptor->setOutputWidth(output_width);
            descriptor->setOutputHeight(output_height);
            descriptor->setInputContentPropertiesEnabled(true);
            descriptor->setInputContentMinScale(MTLFX::TemporalScalerDescriptor::supportedInputContentMinScale(RHI_Context::device));
            descriptor->setInputContentMaxScale(MTLFX::TemporalScalerDescriptor::supportedInputContentMaxScale(RHI_Context::device));
            if (compiler)
                scaler = descriptor->newTemporalScaler(RHI_Context::device, compiler);
            else
                scaler = descriptor->newTemporalScaler(RHI_Context::device);
            descriptor->release();

            if (!scaler)
            {
                SP_LOG_ERROR("MetalFX: failed to create the temporal scaler (%ux%u to %ux%u)", render_max_width, render_max_height, output_width, output_height);
                create_failed = true;
                return;
            }
            scaler->setDepthReversed(true);

            bool usage_valid = has_usage("color", color, scaler->colorTextureUsage());
            usage_valid      = has_usage("depth", depth, scaler->depthTextureUsage()) && usage_valid;
            usage_valid      = has_usage("motion", motion, scaler->motionTextureUsage()) && usage_valid;
            usage_valid      = has_usage("output", output, scaler->outputTextureUsage()) && usage_valid;
            if (!usage_valid)
            {
                scaler_destroy();
                create_failed = true;
            }
        }
    }

    // fsr, xess and dlss have no metal backends, metalfx upscales instead, nrd is a passthrough, see NRD_Dispatch
    void RHI_VendorTechnology::Initialize()
    {
        if (!RHI_Device::Caps().metalfx)
        {
            return;
        }

        metalfx::fx_queue = RHI_Context::device->newCommandQueue();
        if (metalfx::fx_queue)
            metal_utility::set_label(metalfx::fx_queue, "MetalFX");
        else
            SP_LOG_WARNING("MetalFX denoising queue unavailable");

        // The Metal 4 temporal scaler sends an unsupported signpost to the
        // validation encoder. In that case use the same queue as the denoiser.
        const char* validation = std::getenv("MTL_DEBUG_LAYER");
        if ((validation && std::strcmp(validation, "0") != 0) || !MTLFX::TemporalScalerDescriptor::supportsMetal4FX(RHI_Context::device))
            return;

        MTL4::CompilerDescriptor* descriptor = MTL4::CompilerDescriptor::alloc()->init();
        NS::Error* error                     = nullptr;
        metalfx::compiler                    = RHI_Context::device->newCompiler(descriptor, &error);
        descriptor->release();
        if (!metalfx::compiler)
        {
            SP_LOG_WARNING("MetalFX: using the standard Metal scaler because compiler creation failed");
            return;
        }

        metalfx::fence      = RHI_Context::device->newFence();
        metalfx::fence_work = RHI_Context::device->newBuffer(16, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked);
        metal_utility::set_label(metalfx::fence, "metalfx");
        metal_utility::set_label(metalfx::fence_work, "metalfx_fence_work");
        metal_residency::Add(metal_residency::Group::Static, metalfx::fence_work);
    }

    void RHI_VendorTechnology::Shutdown()
    {
        metalfx::scaler_destroy();
        metalfx::denoiser_destroy();
        if (metalfx::fx_queue)
        {
            metalfx::fx_queue->release();
            metalfx::fx_queue = nullptr;
        }

        if (metalfx::fence_work)
        {
            metal_residency::Remove(metalfx::fence_work);
            metalfx::fence_work->release();
            metalfx::fence_work = nullptr;
        }

        if (metalfx::fence)
        {
            metalfx::fence->release();
            metalfx::fence = nullptr;
        }

        if (metalfx::compiler)
        {
            metalfx::compiler->release();
            metalfx::compiler = nullptr;
        }
    }

    void RHI_VendorTechnology::Tick(Cb_Frame* cb_frame, const Vector2& resolution_render, const Vector2& resolution_output, const float resolution_scale)
    {
        metalfx::cb_frame      = cb_frame;
        metalfx::render_width  = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.x), resolution_scale);
        metalfx::render_height = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.y), resolution_scale);

        const uint32_t render_max_width  = static_cast<uint32_t>(resolution_render.x);
        const uint32_t render_max_height = static_cast<uint32_t>(resolution_render.y);
        const uint32_t output_width      = static_cast<uint32_t>(resolution_output.x);
        const uint32_t output_height     = static_cast<uint32_t>(resolution_output.y);
        const bool resolution_changed    =
            render_max_width  != metalfx::render_max_width  ||
            render_max_height != metalfx::render_max_height ||
            output_width      != metalfx::output_width      ||
            output_height     != metalfx::output_height;

        // Only the denoiser depends on the active size inside the allocation.
        if (!resolution_changed && metalfx::denoiser &&
            (metalfx::denoiser->inputWidth() != metalfx::render_width || metalfx::denoiser->inputHeight() != metalfx::render_height))
        {
            RHI_Device::QueueWaitAll();
            metalfx::denoiser_destroy();
            metalfx::denoise_failed = false;
        }
        if (!resolution_changed)
        {
            return;
        }

        metalfx::render_max_width  = render_max_width;
        metalfx::render_max_height = render_max_height;
        metalfx::output_width      = output_width;
        metalfx::output_height     = output_height;
        metalfx::create_failed     = false;

        // metal 4 command buffers don't retain what they use, the scaler can only go once the gpu is done with it
        metalfx::denoise_failed = false;
        if (metalfx::scaler || metalfx::denoiser)
        {
            RHI_Device::QueueWaitAll();
            metalfx::scaler_destroy();
            metalfx::denoiser_destroy();
        }
    }

    void RHI_VendorTechnology::ResetHistory()
    {
        metalfx::reset_history = true;
        metalfx::denoise_reset = true;
    }

    bool RHI_VendorTechnology::FSR_IsAvailable()
    {
        return false;
    }

    void RHI_VendorTechnology::FSR_Shutdown()
    {
    }

    void RHI_VendorTechnology::FSR_ResetHistory()
    {
    }

    void RHI_VendorTechnology::FSR_GenerateJitterSample(float* x, float* y)
    {
        *x = 0.0f;
        *y = 0.0f;
    }

    bool RHI_VendorTechnology::FSR_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output, RHI_Texture* reactive)
    {
        return false;
    }

    float RHI_VendorTechnology::XeSS_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
        return 0.0f;
    }

    bool RHI_VendorTechnology::DLSS_IsReady()
    {
        return true;
    }

    float RHI_VendorTechnology::DLSS_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
        return 0.0f;
    }

    void RHI_VendorTechnology::XeSS_GenerateJitterSample(float* x, float* y)
    {
        *x = 0.0f;
        *y = 0.0f;
    }

    bool RHI_VendorTechnology::DLSS_SanitizeRenderResolution(uint32_t& width, uint32_t& height, uint32_t output_width, uint32_t output_height)
    {
        return false;
    }

    void RHI_VendorTechnology::DLSS_GenerateJitterSample(float* x, float* y)
    {
        *x = 0.0f;
        *y = 0.0f;
    }

    bool RHI_VendorTechnology::XeSS_Dispatch(RHI_Texture* tex_color, RHI_Texture* tex_depth, RHI_Texture* tex_velocity, RHI_Texture* tex_output, RHI_Texture* tex_reactive)
    {
        return false;
    }

    bool RHI_VendorTechnology::DLSS_Dispatch(RHI_Texture* tex_color, RHI_Texture* tex_depth, RHI_Texture* tex_velocity, RHI_Texture* tex_output, RHI_Texture* tex_bias)
    {
        return false;
    }

    float RHI_VendorTechnology::MetalFx_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
        if (!RHI_Device::Caps().metalfx || resolution_render.x <= 0.0f || resolution_render.y <= 0.0f)
        {
            return 0.0f;
        }

        // metalfx upscales by at most this much per axis, less rendered content than that can't fill the output
        const float scale_max = MTLFX::TemporalScalerDescriptor::supportedInputContentMaxScale(RHI_Context::device);
        const float scale_x   = resolution_output.x / (resolution_render.x * scale_max);
        const float scale_y   = resolution_output.y / (resolution_render.y * scale_max);
        return max(scale_x, scale_y);
    }

    bool RHI_VendorTechnology::MetalFx_CanDenoise()
    {
        using namespace metalfx;
        using Descriptor = MTLFX::TemporalDenoisedScalerDescriptor;
        if (!fx_queue || denoise_failed || !Descriptor::supportsDevice(RHI_Context::device))
            return false;

        if (render_width < 64 || render_height < 64)
            return false;

        const float max_scale = Descriptor::supportedInputContentMaxScale(RHI_Context::device);
        return render_width <= output_width && render_height <= output_height &&
            output_width <= render_width * max_scale && output_height <= render_height * max_scale;
    }

    bool RHI_VendorTechnology::MetalFx_Denoise(const Cb_Frame& frame, RHI_Texture* color, RHI_Texture* depth, RHI_Texture* motion,
                                              RHI_Texture* output, RHI_Texture* diffuse, RHI_Texture* specular, RHI_Texture* normal,
                                              RHI_Texture* roughness, RHI_Texture* hit_distance)
    {
        using namespace metalfx;
        auto native = [](RHI_Texture* texture) { return static_cast<MTL::Texture*>(texture->GetRhiResource()); };
        RHI_CommandList* list = RHI_Device::Cmd();
        auto& state = *static_cast<metal_encoder::State*>(list->GetRhiState());

        if (!denoiser)
        {
            auto* desc = MTLFX::TemporalDenoisedScalerDescriptor::alloc()->init();
            desc->setInputWidth(render_width);
            desc->setInputHeight(render_height);
            desc->setOutputWidth(output_width);
            desc->setOutputHeight(output_height);
            desc->setColorTextureFormat(native(color)->pixelFormat());
            desc->setDepthTextureFormat(native(depth)->pixelFormat());
            desc->setMotionTextureFormat(native(motion)->pixelFormat());
            desc->setDiffuseAlbedoTextureFormat(native(diffuse)->pixelFormat());
            desc->setSpecularAlbedoTextureFormat(native(specular)->pixelFormat());
            desc->setNormalTextureFormat(native(normal)->pixelFormat());
            desc->setRoughnessTextureFormat(native(roughness)->pixelFormat());
            desc->setSpecularHitDistanceTextureEnabled(true);
            desc->setSpecularHitDistanceTextureFormat(native(hit_distance)->pixelFormat());
            desc->setOutputTextureFormat(native(output)->pixelFormat());
            // The renderer already exposes the input before AA and reverses it after AA.
            desc->setAutoExposureEnabled(false);
            denoiser = desc->newTemporalDenoisedScaler(RHI_Context::device);
            desc->release();
            if (!denoiser ||
                !has_usage("color", native(color), denoiser->colorTextureUsage()) ||
                !has_usage("depth", native(depth), denoiser->depthTextureUsage()) ||
                !has_usage("motion", native(motion), denoiser->motionTextureUsage()) ||
                !has_usage("diffuse", native(diffuse), denoiser->diffuseAlbedoTextureUsage()) ||
                !has_usage("specular", native(specular), denoiser->specularAlbedoTextureUsage()) ||
                !has_usage("normal", native(normal), denoiser->normalTextureUsage()) ||
                !has_usage("roughness", native(roughness), denoiser->roughnessTextureUsage()) ||
                !has_usage("hit distance", native(hit_distance), denoiser->specularHitDistanceTextureUsage()) ||
                !has_usage("output", native(output), denoiser->outputTextureUsage()))
            {
                SP_LOG_WARNING("MetalFX denoising unavailable at %ux%u to %ux%u, using temporal scaling", render_width, render_height, output_width, output_height);
                denoiser_destroy();
                denoise_failed = true;
                return false;
            }
            denoiser->setDepthReversed(true);
            denoiser->setPreExposure(1.0f);
            SP_LOG_INFO("MetalFX denoising enabled (%ux%u to %ux%u)", render_width, render_height, output_width, output_height);
        }

        // Only a manually reduced render scale needs cropped inputs. Native and
        // fixed render-to-output upscaling use the renderer's textures directly.
        array<MTL::Texture*, 3> inputs = { native(color), native(depth), native(motion) };
        const bool subrect = render_width != render_max_width || render_height != render_max_height;
        if (subrect)
        {
            for (size_t i = 0; i < inputs.size(); ++i)
            {
                if (cropped[i])
                    continue;

                auto* desc = MTL::TextureDescriptor::texture2DDescriptor(inputs[i]->pixelFormat(), render_width, render_height, false);
                desc->setStorageMode(MTL::StorageModePrivate);
                desc->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
                cropped[i] = RHI_Context::device->newTexture(desc);
                if (!cropped[i])
                {
                    denoise_failed = true;
                    return false;
                }
                metal_residency::Add(metal_residency::Group::Screen, cropped[i]);
            }
        }

        list->PrepareForExternalWrite(output);
        RHI_CommandList::RenderPassEnd();
        list->FlushBarriers();
        if (subrect)
        {
            auto* encoder = metal_encoder::compute(list->GetRhiResource(), state, true);
            const MTL::Origin origin(0, 0, 0);
            for (size_t i = 0; i < inputs.size(); ++i)
            {
                encoder->copyFromTexture(inputs[i], 0, 0, origin, MTL::Size(render_width, render_height, 1), cropped[i], 0, 0, origin);
            }
            inputs = cropped;
        }
        if (!list->begin_metal_pass(fx_queue))
            return false;

        const float x =  0.5f * render_width;
        const float y = -0.5f * render_height;
        denoiser->setJitterOffsetX(frame.taa_jitter_current.x * x);
        denoiser->setJitterOffsetY(frame.taa_jitter_current.y * y);
        denoiser->setMotionVectorScaleX(-x);
        denoiser->setMotionVectorScaleY(-y);
        denoiser->setWorldToViewMatrix(to_metal(frame.view));
        denoiser->setViewToClipMatrix(to_metal(frame.projection));
        denoiser->setShouldResetHistory(denoise_reset || frame.frame != last_frame + 1);
        denoiser->setColorTexture(inputs[0]);
        denoiser->setDepthTexture(inputs[1]);
        denoiser->setMotionTexture(inputs[2]);
        denoiser->setDiffuseAlbedoTexture(native(diffuse));
        denoiser->setSpecularAlbedoTexture(native(specular));
        denoiser->setNormalTexture(native(normal));
        denoiser->setRoughnessTexture(native(roughness));
        denoiser->setSpecularHitDistanceTexture(native(hit_distance));
        denoiser->setOutputTexture(native(output));
        denoiser->encodeToCommandBuffer(state.external);
        finish_pass(state, &denoise_failed);
        last_frame = frame.frame;
        denoise_reset = false;
        reset_history = true;

        for (RHI_Texture* texture : { color, depth, motion, diffuse, specular, normal, roughness, hit_distance })
            list->AdoptComputeShaderResource(texture);
        list->AdoptUnorderedAccess(output);
        list->restore_after_external_pass();
        return true;
    }

    bool RHI_VendorTechnology::MetalFx_Dispatch(RHI_Texture* tex_color, RHI_Texture* tex_depth, RHI_Texture* tex_velocity, RHI_Texture* tex_output)
    {
        metalfx::denoise_reset = true;
        if ((!metalfx::compiler && !metalfx::fx_queue) || !metalfx::cb_frame || metalfx::create_failed)
        {
            return false;
        }

        MTL::Texture* color  = static_cast<MTL::Texture*>(tex_color->GetRhiResource());
        MTL::Texture* depth  = static_cast<MTL::Texture*>(tex_depth->GetRhiResource());
        MTL::Texture* motion = static_cast<MTL::Texture*>(tex_velocity->GetRhiResource());
        MTL::Texture* output = static_cast<MTL::Texture*>(tex_output->GetRhiResource());
        if (!metalfx::scaler)
        {
            metalfx::scaler_create(color, depth, motion, output);
            if (!metalfx::scaler)
            {
                return false;
            }
        }

        RHI_CommandList* cmd_list   = RHI_Device::Cmd();
        metal_encoder::State& state = *static_cast<metal_encoder::State*>(cmd_list->GetRhiState());

        cmd_list->PrepareForExternalWrite(tex_output);
        RHI_CommandList::RenderPassEnd();
        cmd_list->FlushBarriers();

        void* cmd_buffer = cmd_list->GetRhiResource();
        if (metalfx::compiler)
        {
            // An empty encoder drops its fence update, so issue a small fill.
            MTL4::ComputeCommandEncoder* encoder = metal_encoder::compute(cmd_buffer, state, true);
            encoder->fillBuffer(metalfx::fence_work, NS::Range(0, 4), 0);
            encoder->updateFence(metalfx::fence, MTL::StageDispatch | MTL::StageBlit);
            metal_encoder::end(state);
        }
        else if (!cmd_list->begin_metal_pass(metalfx::fx_queue))
        {
            return false;
        }

        // the jitter is the ndc offset of the projection, metalfx wants pixels, y down
        const float width  = static_cast<float>(metalfx::render_width);
        const float height = static_cast<float>(metalfx::render_height);
        metalfx::scaler->setJitterOffsetX(metalfx::cb_frame->taa_jitter_current.x * 0.5f * width);
        metalfx::scaler->setJitterOffsetY(-metalfx::cb_frame->taa_jitter_current.y * 0.5f * height);

        // the velocity is current minus previous in ndc, metalfx wants current to previous in pixels, y down
        metalfx::scaler->setMotionVectorScaleX(-0.5f * width);
        metalfx::scaler->setMotionVectorScaleY(0.5f * height);

        metalfx::scaler->setColorTexture(color);
        metalfx::scaler->setDepthTexture(depth);
        metalfx::scaler->setMotionTexture(motion);
        metalfx::scaler->setOutputTexture(output);
        metalfx::scaler->setInputContentWidth(metalfx::render_width);
        metalfx::scaler->setInputContentHeight(metalfx::render_height);
        metalfx::scaler->setReset(metalfx::reset_history);
        if (metalfx::compiler)
        {
            metalfx::scaler->setFence(metalfx::fence);
            static_cast<MTL4FX::TemporalScaler*>(metalfx::scaler)->encodeToCommandBuffer(static_cast<MTL4::CommandBuffer*>(cmd_buffer));
            MTL4::ComputeCommandEncoder* encoder = metal_encoder::compute(cmd_buffer, state, true);
            encoder->waitForFence(metalfx::fence, MTL::StageDispatch | MTL::StageBlit);
        }
        else
        {
            static_cast<MTLFX::TemporalScaler*>(metalfx::scaler)->encodeToCommandBuffer(state.external);
            metalfx::finish_pass(state, &metalfx::create_failed);
        }
        metalfx::reset_history = false;

        cmd_list->AdoptComputeShaderResource(tex_color);
        cmd_list->AdoptComputeShaderResource(tex_depth);
        cmd_list->AdoptComputeShaderResource(tex_velocity);
        cmd_list->AdoptUnorderedAccess(tex_output);
        cmd_list->restore_after_external_pass();

        return true;
    }

    void RHI_VendorTechnology::NRD_ReleaseGi() {}

    bool RHI_VendorTechnology::NRD_Dispatch(
        Nrd_Preset preset, RHI_Texture* tex_mv, RHI_Texture* tex_normal_roughness, RHI_Texture* tex_view_z, RHI_Texture* tex_signal_in, RHI_Texture* tex_signal_out,
        const Vector3* light_direction, uint32_t shadow_denoiser_index, uint32_t eye, RHI_Texture* tex_specular_in, RHI_Texture* tex_specular_out, bool checkerboard, RHI_Texture* tex_translucency, uint32_t reference_samples)
    {
        // a copied checkerboard signal stays packed, the renderer expands it itself when this fails
        if (checkerboard)
            return false;

        // nrd has no metal backend, reblur signals go through unfiltered, pack and unpack are exact inverses so the
        // renderer's unpack still remodulates them and averages a still camera into a converged image
        // sigma shadows use another encoding, they take the renderer's own fallback
        if (preset == Nrd_Preset::Shadows || !tex_signal_in || !tex_signal_out)
            return false;

        RHI_CommandList::Copy(tex_signal_in, tex_signal_out, false);
        if (tex_specular_in && tex_specular_out)
        {
            RHI_CommandList::Copy(tex_specular_in, tex_specular_out, false);
        }

        return true;
    }
}
