/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========================
#include "vendor_technology.h"
#include "../rendering/resources/buffers.h"
//====================================

// include after NRD.h
#ifdef _WIN32
namespace spartan
{
    namespace nrd_common
    {
        constexpr nrd::Identifier id_gi              = 0;
        constexpr nrd::Identifier id_reflections     = 1;
        constexpr nrd::Identifier id_shadows         = 2;
        constexpr nrd::Identifier id_shadows_local0  = 3;

        inline uint32_t get_gi_rect_dimension(uint32_t dimension, float render_dimension, float resolution_scale)
        {
            // Match get_render_uv_scale(): round the G-buffer rectangle before
            // mapping it into the independently sized ReSTIR allocation.
            const float active_render_dimension = (std::max)(std::floor(render_dimension * resolution_scale), 1.0f);
            const float uv_scale = active_render_dimension / (std::max)(render_dimension, 1.0f);
            return static_cast<uint32_t>(static_cast<float>(dimension) * uv_scale);
        }

        // engine uses row vectors (v * m), nrd uses column vectors (m * v), so pass the transpose
        inline void copy_matrix_for_nrd(float destination[16], const math::Matrix& matrix)
        {
            const math::Matrix transposed = matrix.Transposed();
            memcpy(destination, transposed.Data(), sizeof(float) * 16);
        }

        // actual guide UV = scale * NRD pixel UV + offset. Test the active
        // rectangle: a noninteger allocation ratio can still have uniform
        // guide spacing throughout the smaller rendered viewport.
        inline math::Vector2 get_gi_grid_axis(uint32_t dimension, uint32_t rect, float guide_dimension, float resolution_scale)
        {
            const uint32_t guide = static_cast<uint32_t>(guide_dimension);
            if (dimension == 0 || rect == 0 || guide < dimension)
                return math::Vector2(1.0f, 0.0f);
            const uint32_t stride = guide / dimension;
            const uint32_t first = guide / (2 * dimension);
            const uint32_t last = static_cast<uint32_t>((static_cast<uint64_t>(2 * rect - 1) * guide) / (2 * dimension));
            // floor((i + 1/2) * guide / dimension) - i * stride is
            // nondecreasing. Equal endpoints prove every residual is equal.
            if (last - first != (rect - 1) * stride)
                return math::Vector2(1.0f, 0.0f);
            const float active = (std::max)(std::floor(guide_dimension * resolution_scale), 1.0f);
            return math::Vector2(static_cast<float>(rect * stride) / active,
                (static_cast<float>(first) + 0.5f - 0.5f * stride) / active);
        }

        inline math::Matrix map_gi_projection(const math::Matrix& projection, const math::Vector2& x, const math::Vector2& y)
        {
            // Row-vector clip transform, preserving clip Z and W.
            const math::Matrix mapping(
                1.0f / x.x, 0, 0, 0,
                0, 1.0f / y.x, 0, 0,
                0, 0, 1, 0,
                (1.0f - 2.0f * x.y - x.x) / x.x, (y.x - 1.0f + 2.0f * y.y) / y.x, 0, 1);
            return projection * mapping;
        }

        // the frame buffer has no previous view for the right eye, so a right eye instance remembers its own
        struct view_history
        {
            math::Matrix world_to_view;
            math::Matrix view_to_clip;
            math::Vector3 camera_position = math::Vector3::Zero;
            bool valid                    = false;
        };

        inline void fill_common_settings(
            nrd::CommonSettings& settings,
            const Cb_Frame* cb_frame,
            uint32_t width,
            uint32_t height,
            uint32_t rect_width,
            uint32_t rect_height,
            uint32_t rect_width_prev,
            uint32_t rect_height_prev,
            bool reset_history,
            Denoise_Signal preset,
            uint32_t eye,
            view_history& history
        )
        {
            settings = {};

            // unjittered projection directly from cb_frame->projection (avoiding Invert(view) * (view * proj), which
            // suffers catastrophic float32 cancellation at km-scale world coordinates and corrupts view_to_clip.m33)
            const bool right_eye = eye == 1 && cb_frame->is_multiview != 0;
            const math::Vector3 camera_pos      = right_eye ? cb_frame->camera_position_right : cb_frame->camera_position;
            math::Vector3       camera_pos_prev = cb_frame->camera_position_previous;

            math::Matrix world_to_view = right_eye ? cb_frame->view_right : cb_frame->view;
            math::Matrix view_to_clip  = right_eye
                ? cb_frame->projection_right
                : cb_frame->projection * math::Matrix::CreateTranslation(math::Vector3(-cb_frame->taa_jitter_current.x, -cb_frame->taa_jitter_current.y, 0.0f));

            math::Matrix world_to_view_prev = cb_frame->view_previous;
            math::Matrix view_to_clip_prev  = cb_frame->projection_previous * math::Matrix::CreateTranslation(math::Vector3(-cb_frame->taa_jitter_previous.x, -cb_frame->taa_jitter_previous.y, 0.0f));
            if (right_eye)
            {
                const bool has_history = history.valid && !reset_history;
                world_to_view_prev     = has_history ? history.world_to_view : world_to_view;
                view_to_clip_prev      = has_history ? history.view_to_clip : view_to_clip;
                camera_pos_prev        = has_history ? history.camera_position : camera_pos;
            }
            history.world_to_view   = world_to_view;
            history.view_to_clip    = view_to_clip;
            history.camera_position = camera_pos;
            history.valid           = true;

            // center NRD's world space at the current camera position so multi-kilometer world translations never
            // degrade float32 reprojection or tangent-plane tests inside NRD; normals and screen-space MVs are invariant
            world_to_view.m30 = 0.0f;
            world_to_view.m31 = 0.0f;
            world_to_view.m32 = 0.0f;
            const math::Vector3 camera_delta = camera_pos - camera_pos_prev;
            world_to_view_prev.m30 = camera_delta.x * world_to_view_prev.m00 + camera_delta.y * world_to_view_prev.m10 + camera_delta.z * world_to_view_prev.m20;
            world_to_view_prev.m31 = camera_delta.x * world_to_view_prev.m01 + camera_delta.y * world_to_view_prev.m11 + camera_delta.z * world_to_view_prev.m21;
            world_to_view_prev.m32 = camera_delta.x * world_to_view_prev.m02 + camera_delta.y * world_to_view_prev.m12 + camera_delta.z * world_to_view_prev.m22;

            math::Vector2 grid_x(1.0f, 0.0f), grid_y(1.0f, 0.0f), grid_x_prev(1.0f, 0.0f), grid_y_prev(1.0f, 0.0f);
            if (preset == Denoise_Signal::Gi || width < static_cast<uint32_t>(cb_frame->resolution_render.x) || height < static_cast<uint32_t>(cb_frame->resolution_render.y))
            {
                grid_x = get_gi_grid_axis(width, rect_width, cb_frame->resolution_render.x, cb_frame->resolution_scale);
                grid_y = get_gi_grid_axis(height, rect_height, cb_frame->resolution_render.y, cb_frame->resolution_scale);
                grid_x_prev = get_gi_grid_axis(width, rect_width_prev, cb_frame->resolution_render.x, cb_frame->resolution_scale_previous);
                grid_y_prev = get_gi_grid_axis(height, rect_height_prev, cb_frame->resolution_render.y, cb_frame->resolution_scale_previous);
                view_to_clip = map_gi_projection(view_to_clip, grid_x, grid_y);
                view_to_clip_prev = map_gi_projection(view_to_clip_prev, grid_x_prev, grid_y_prev);
            }

            copy_matrix_for_nrd(settings.viewToClipMatrix, view_to_clip);
            copy_matrix_for_nrd(settings.viewToClipMatrixPrev, view_to_clip_prev);
            copy_matrix_for_nrd(settings.worldToViewMatrix, world_to_view);
            copy_matrix_for_nrd(settings.worldToViewMatrixPrev, world_to_view_prev);

            settings.motionVectorScale[0] = 1.0f;
            settings.motionVectorScale[1] = 1.0f;
            // ReSTIR GI, RT reflections, and RT shadows all supply previous-minus-current view depth as well as UV motion
            // so moving objects (e.g. cars) never lose SIGMA/REBLUR history along view Z.
            settings.motionVectorScale[2] = (preset == Denoise_Signal::Gi || preset == Denoise_Signal::Reflections || preset == Denoise_Signal::Shadows) ? 1.0f : 0.0f;

            // NRD wants the sample offset in pixels, opposite to the projected geometry displacement.
            // Convert NDC to the denoising grid, including reduced-resolution denoisers.
            auto clamp_nrd_jitter = [](float value) -> float
            {
                if (!std::isfinite(value))
                {
                    return 0.0f;
                }

                return (std::max)(-0.5f, (std::min)(value, 0.5f));
            };

            if (preset == Denoise_Signal::Reference)
            {
                // Reference path-tracing guides are traced through pixel centers without TAA jitter.
                settings.cameraJitter[0]     = 0.0f;
                settings.cameraJitter[1]     = 0.0f;
                settings.cameraJitterPrev[0] = 0.0f;
                settings.cameraJitterPrev[1] = 0.0f;
            }
            else
            {
                // nrd expects the pixel-space jitter offset (-taa_jitter.x * 0.5 * w, +taa_jitter.y * 0.5 * h)
                settings.cameraJitter[0]     = clamp_nrd_jitter(-cb_frame->taa_jitter_current.x * 0.5f * rect_width / grid_x.x);
                settings.cameraJitter[1]     = clamp_nrd_jitter( cb_frame->taa_jitter_current.y * 0.5f * rect_height / grid_y.x);
                settings.cameraJitterPrev[0] = clamp_nrd_jitter(-cb_frame->taa_jitter_previous.x * 0.5f * rect_width_prev / grid_x_prev.x);
                settings.cameraJitterPrev[1] = clamp_nrd_jitter( cb_frame->taa_jitter_previous.y * 0.5f * rect_height_prev / grid_y_prev.x);
            }

            // the textures stay full size and resolution scale renders into their top left corner, nrd reconstructs
            // positions and reprojects over the rect, so it has to be the scaled area the image actually covers
            settings.resourceSize[0]     = static_cast<uint16_t>(width);
            settings.resourceSize[1]     = static_cast<uint16_t>(height);
            settings.resourceSizePrev[0] = static_cast<uint16_t>(width);
            settings.resourceSizePrev[1] = static_cast<uint16_t>(height);
            settings.rectSize[0]         = static_cast<uint16_t>(rect_width);
            settings.rectSize[1]         = static_cast<uint16_t>(rect_height);
            settings.rectSizePrev[0]     = static_cast<uint16_t>(rect_width_prev);
            settings.rectSizePrev[1]     = static_cast<uint16_t>(rect_height_prev);

            settings.timeDeltaBetweenFrames             = cb_frame->delta_time * 1000.0f;
            settings.denoisingRange                     = (std::max)(cb_frame->camera_far * 0.99f, 1.0f);
            settings.disocclusionThreshold              = (preset == Denoise_Signal::Reflections) ? 0.04f : ((preset == Denoise_Signal::Shadows) ? 0.02f : 0.01f);
            settings.cameraAttachedReflectionMaterialID = (preset == Denoise_Signal::Reflections) ? 1.0f : 999.0f;
            // Each reference dispatch filters the accumulated FP32 mean spatially without clearing internal pools every frame.
            settings.frameIndex                 = preset == Denoise_Signal::Reference ? 0 : cb_frame->frame;
            settings.accumulationMode           = reset_history
                ? nrd::AccumulationMode::CLEAR_AND_RESTART
                : (preset == Denoise_Signal::Reference ? nrd::AccumulationMode::RESTART : nrd::AccumulationMode::CONTINUE);
            settings.isMotionVectorInWorldSpace = false;
        }

        inline uint32_t get_accumulated_frame_num(float accumulation_time, uint32_t max_frame_num, float delta_time)
        {
            const float fps          = delta_time > 0.0f ? 1.0f / delta_time : 60.0f;
            const uint32_t frame_num = nrd::GetMaxAccumulatedFrameNum(accumulation_time, fps);

            return (std::min)((std::max)(frame_num, 1u), max_frame_num);
        }

        // nrd integration asserts frameIndex advances by 1, scene loads and minimize skip frames
        inline bool resolve_history_reset(bool reset_requested, uint32_t engine_frame, uint32_t& last_settings_frame)
        {
            bool reset = reset_requested;
            if (last_settings_frame != UINT32_MAX && engine_frame != last_settings_frame && engine_frame != last_settings_frame + 1)
            {
                reset = true;
            }

            last_settings_frame = engine_frame;

            return reset;
        }

        // Unified ReSTIR diffuse/specular, variance-guided luminance-edge-stopping RELAX
        inline void fill_preset_gi(nrd::RelaxSettings& settings, float delta_time)
        {
            settings                                    = {};
            settings.diffusePrepassBlurRadius           = 35.0f;
            settings.specularPrepassBlurRadius          = 20.0f;
            settings.diffuseMaxAccumulatedFrameNum      = get_accumulated_frame_num(1.5f, nrd::RELAX_MAX_HISTORY_FRAME_NUM, delta_time);
            settings.diffuseMaxFastAccumulatedFrameNum  = (std::min)(settings.diffuseMaxAccumulatedFrameNum, (std::max)(4u, get_accumulated_frame_num(0.25f, settings.diffuseMaxAccumulatedFrameNum, delta_time)));
            settings.specularMaxAccumulatedFrameNum     = get_accumulated_frame_num(1.25f, nrd::RELAX_MAX_HISTORY_FRAME_NUM, delta_time);
            settings.specularMaxFastAccumulatedFrameNum = (std::min)(settings.specularMaxAccumulatedFrameNum, (std::max)(4u, get_accumulated_frame_num(0.25f, settings.specularMaxAccumulatedFrameNum, delta_time)));
            const uint32_t min_fast                     = (std::min)(settings.diffuseMaxFastAccumulatedFrameNum, settings.specularMaxFastAccumulatedFrameNum);
            settings.historyFixFrameNum                 = (std::min)(3u, min_fast > 0u ? min_fast - 1u : 0u);
            settings.diffusePhiLuminance                = 3.0f;
            settings.specularPhiLuminance               = 2.6f;
            settings.minHitDistanceWeight               = 0.02f;
            settings.atrousIterationNum                 = 5u;
            settings.lobeAngleFraction                  = 0.5f;
            settings.specularLobeAngleSlack             = 0.12f;
            settings.roughnessFraction                  = 0.15f;
            settings.hitDistanceReconstructionMode      = nrd::HitDistanceReconstructionMode::AREA_3X3;
            settings.enableAntiFirefly                  = true;
            settings.enableRoughnessEdgeStopping        = true;
        }

        // Progressive reference path tracer: spatial-only RELAX diffuse + specular on the accumulated FP32 mean.
        // Filter radii and A-trous passes scale down as sample count rises so 1-spp is smooth while
        // higher sample counts preserve fine contact shadows and micro-details.
        inline void fill_preset_reference(nrd::RelaxSettings& settings, uint32_t samples)
        {
            const float sample_count                    = static_cast<float>((std::max)(samples, 1u));
            const float scale                           = 1.0f / sqrtf(sample_count);
            settings                                    = {};
            settings.diffusePrepassBlurRadius           = (std::max)(2.0f, 30.0f * scale);
            settings.specularPrepassBlurRadius          = (std::max)(1.0f, 15.0f * scale);
            settings.diffuseMaxAccumulatedFrameNum      = 30u;
            settings.diffuseMaxFastAccumulatedFrameNum  = 6u;
            settings.specularMaxAccumulatedFrameNum     = 30u;
            settings.specularMaxFastAccumulatedFrameNum = 6u;
            settings.historyFixFrameNum                 = samples <= 4u ? 3u : 0u;
            settings.historyFixBasePixelStride          = samples <= 1u ? 14u : (samples <= 2u ? 8u : 4u);
            settings.diffusePhiLuminance                = samples <= 4u ? 3.0f : 2.0f;
            settings.specularPhiLuminance               = samples <= 4u ? 2.0f : 1.2f;
            settings.minHitDistanceWeight               = 0.02f;
            settings.atrousIterationNum                 = samples <= 4u ? 5u : (samples <= 16u ? 4u : (samples <= 64u ? 3u : 2u));
            settings.lobeAngleFraction                  = 0.4f;
            settings.specularLobeAngleSlack             = 0.08f;
            settings.roughnessFraction                  = 0.15f;
            settings.hitDistanceReconstructionMode      = nrd::HitDistanceReconstructionMode::OFF;
            settings.enableAntiFirefly                  = true;
            settings.enableRoughnessEdgeStopping        = true;
        }

        // rt reflections, specular reblur with post-blur temporal stabilization, firefly suppression, and hit-distance tracking
        inline void fill_preset_reflections(nrd::ReblurSettings& settings, float delta_time, bool checkerboard)
        {
            settings                                    = {};
            settings.hitDistanceParameters.A            = 3.0f;
            settings.hitDistanceParameters.B            = 0.1f;
            settings.hitDistanceParameters.C            = 20.0f;
            settings.antilagSettings.luminanceSigmaScale  = 2.5f;
            settings.antilagSettings.luminanceSensitivity = 2.5f;
            // Only true near-mirror surfaces (roughness < 0.02, e.g. animated water) shorten history; clearcoat car paint
            // (~0.03-0.06) needs enough frames under 2x1 checkerboard to avoid starving into 1-2 sample flicker.
            settings.responsiveAccumulationSettings.roughnessThreshold     = 0.02f;
            settings.responsiveAccumulationSettings.minAccumulatedFrameNum = checkerboard ? 6u : 4u;
            // the shaders trace the pixel where (x ^ y ^ frame) is even (BLACK); NRD only inverts specular
            // orientation for DIFFUSE_SPECULAR, whereas specular-only REBLUR_SPECULAR uses checkerboardMode directly
            settings.checkerboardMode                           = checkerboard ? nrd::CheckerboardMode::BLACK : nrd::CheckerboardMode::OFF;
            settings.specularPrepassBlurRadius                  = checkerboard ? 24.0f : 16.0f;
            // Under checkerboard, the specular pre-pass performs checkerboard spatial reconstruction on the radiance signal itself.
            settings.usePrepassOnlyForSpecularMotionEstimation  = false;
            settings.maxAccumulatedFrameNum                     = get_accumulated_frame_num(nrd::REBLUR_DEFAULT_ACCUMULATION_TIME, nrd::REBLUR_MAX_HISTORY_FRAME_NUM, delta_time);
            // Keep fast history 5-6x shorter than main history at all frame rates (values >= maxAccumulatedFrameNum disable it in NRD).
            const uint32_t fast_cap                             = (std::max)(4u, settings.maxAccumulatedFrameNum / 5u);
            settings.maxFastAccumulatedFrameNum                 = (std::min)(fast_cap, (std::max)(4u, get_accumulated_frame_num(0.10f, fast_cap, delta_time)));
            settings.maxStabilizedFrameNum                      = nrd::REBLUR_MAX_HISTORY_FRAME_NUM;
            settings.historyFixFrameNum                         = (std::min)(3u, settings.maxFastAccumulatedFrameNum > 0u ? settings.maxFastAccumulatedFrameNum - 1u : 0u);
            settings.fastHistoryClampingSigmaScale              = 1.8f;
            settings.minHitDistanceWeight                       = 0.1f;
            settings.minBlurRadius                              = 1.0f;
            settings.maxBlurRadius                              = 24.0f;
            settings.lobeAngleFraction                          = 0.5f;
            settings.roughnessFraction                          = 0.15f;
            settings.planeDistanceSensitivity                   = 0.05f;
            settings.fireflySuppressorMinRelativeScale          = 1.35f;
            settings.hitDistanceReconstructionMode              = nrd::HitDistanceReconstructionMode::OFF;
            settings.enableAntiFirefly                          = true;
        }

        // directional & local rt shadows, sigma penumbra reconstruction
        inline void fill_preset_shadows(nrd::SigmaSettings& settings, const float light_direction[3], bool is_local, float delta_time)
        {
            settings                          = {};
            settings.lightDirection[0]        = is_local ? 0.0f : light_direction[0];
            settings.lightDirection[1]        = is_local ? 0.0f : light_direction[1];
            settings.lightDirection[2]        = is_local ? 0.0f : light_direction[2];
            settings.planeDistanceSensitivity = is_local ? 0.04f : 0.02f;
            // With inline shadow-edge refinement in ray_traced_shadows_fill, every boundary pixel is full-rate
            // every frame, so keep SIGMA temporal history short (2 frames max) to prevent moving-shadow & tree-leaf smearing.
            settings.maxStabilizedFrameNum    = get_accumulated_frame_num(0.025f, 2u, delta_time);
        }
    }
}
#endif
