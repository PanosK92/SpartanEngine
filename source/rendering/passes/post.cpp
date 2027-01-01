/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include "../renderer_internal.h"
#include "../../profiling/profiler.h"
#include "../../world/entity.h"
#include "../../world/world.h"
#include "../../world/components/camera.h"
#include "../../world/components/particle_system.h"
#include "../../world/environment/particle_wake.h"
#include "../../world/environment/particle_fluid.h"
#include "../../rhi/command_list.h"
#include "../../rhi/queue.h"
#include "../../rhi/acceleration_structure.h"
#include "../../rhi/buffer.h"
#include "../../rhi/device.h"
#include "../../rhi/shader.h"
#include "../../rhi/vendor_technology.h"
#include "../../rhi/frame_generation.h"
#include "../../xr/xr.h"
#include "../../../data/shaders/shared_taau.h"
//=============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        TConsoleVar<float> grade_exposure  ("r.grade.exposure",   0.0f, "Exposure trim in stops after camera metering");
        TConsoleVar<float> local_exposure  ("r.grade.local_exposure", 0.8f, "Local highlight and shadow recovery for automatic cameras, 0 disables it");
        TConsoleVar<float> grade_warmth    ("r.grade.warmth",     0.0f, "White balance from cool to warm");
        TConsoleVar<float> grade_tint      ("r.grade.tint",       0.0f, "White balance from green to magenta");
        TConsoleVar<float> grade_contrast  ("r.grade.contrast",   0.0f, "Midtone contrast around 18 percent grey");
        TConsoleVar<float> grade_highlights("r.grade.highlights", 0.0f, "Highlight brightness above middle grey before tone mapping");
        TConsoleVar<float> grade_saturation("r.grade.saturation", 1.0f, "Colour saturation, 0 for greyscale");
        TConsoleVar<bool> vapor_vrs("r.vapor_vrs", true, "Share shading for nearby translucent mist away from depth edges");

        // The render thread can fall back after the main thread selects a method.
        atomic<Renderer_AntiAliasing_Upsampling> active_upscaler{Renderer_AntiAliasing_Upsampling::AA_Off_Upscale_Linear};

        struct cinematic_overlay
        {
            float fade     = 0.0f;
            Vector3 color  = Vector3::Zero;
            float aspect   = 0.0f;
        } cinematic;
    }

    void Renderer::SetCinematicOverlay(float fade, const Vector3& fade_color, float letterbox_aspect)
    {
        cinematic.fade   = isfinite(fade) ? clamp(fade, 0.0f, 1.0f) : 0.0f;
        cinematic.color  = fade_color;
        cinematic.aspect = isfinite(letterbox_aspect) && letterbox_aspect >= 0.5f ? letterbox_aspect : 0.0f;
    }

    template<typename F>
    void Renderer::Pass_Compute(const char* name, Renderer_Shader shader_enum, RHI_Texture* tex_in, RHI_Texture* tex_out, F setup)
    {
        RenderPass pass(name, shader_enum);
        pass.Bind(Renderer_BindingsSrv::tex, tex_in);
        pass.Bind(Renderer_BindingsUav::tex, tex_out);

        if constexpr (!std::is_null_pointer_v<F>)
        {
            setup(pass);
        }

        pass.Dispatch(tex_out);
    }

    void Renderer::Pass_ScreenSpaceAmbientOcclusion()
    {
        if (!WantsSsao())
        {
            return;
        }

        // ssao uses a single depth view, skip in stereo so the right eye is not darkened by left eye occlusion
        if (IsStereoView())
        {
            return;
        }

        RHI_Texture* tex_ssao   = GetRenderTarget(Renderer_RenderTarget::ssao);
        RHI_Texture* tex_hist_0 = GetRenderTarget(Renderer_RenderTarget::ssao_history_0);
        RHI_Texture* tex_hist_1 = GetRenderTarget(Renderer_RenderTarget::ssao_history_1);
        RHI_Texture* tex_meta_0 = GetRenderTarget(Renderer_RenderTarget::ssao_history_meta_0);
        RHI_Texture* tex_meta_1 = GetRenderTarget(Renderer_RenderTarget::ssao_history_meta_1);
        RHI_Texture* tex_raw    = GetRenderTarget(Renderer_RenderTarget::ssao_raw);
        RHI_Texture* tex_packed = GetRenderTarget(Renderer_RenderTarget::ssao_packed);
        if (!tex_ssao || !tex_hist_0 || !tex_hist_1 || !tex_meta_0 || !tex_meta_1 || !tex_raw || !tex_packed)
        {
            return;
        }

        const uint32_t history_write   = m_pass_state.ssao_history.Write();
        const uint32_t history_read    = m_pass_state.ssao_history.Read();
        RHI_Texture* tex_history_read  = history_read == 0 ? tex_hist_0 : tex_hist_1;
        RHI_Texture* tex_history_write = history_write == 0 ? tex_hist_0 : tex_hist_1;
        RHI_Texture* tex_meta_read     = history_read == 0 ? tex_meta_0 : tex_meta_1;
        RHI_Texture* tex_meta_write    = history_write == 0 ? tex_meta_0 : tex_meta_1;

        RenderPass pass("screen_space_ambient_occlusion");
        pass.CommonTextures(rhi_all_mips, false);

        // cortao prepass, linear depth with a coarse normal packed into every mip in one dispatch
        const uint32_t packed_mip_count = tex_packed->GetMipCount();
        pass.Shader(Renderer_Shader::ssao_prepass_c);
        pass.Bind(Renderer_BindingsUav::tex_spd, tex_packed, 0, packed_mip_count);
        pass.Set(pass_ssao::mip_count, packed_mip_count);
        pass.Dispatch(tex_packed, GetResolutionScale());

        // cortao main pass, this frame's occlusion and bent normal
        pass.Shader(Renderer_Shader::ssao_c);
        pass.Bind(Renderer_BindingsSrv::tex3,  tex_packed);
        pass.Bind(Renderer_BindingsSrv::tex4,  Renderer_StandardTexture::Cortao_bent_normal_lut);
        pass.Bind(Renderer_BindingsSrv::tex3d, Renderer_StandardTexture::Cortao_occluder_lut);
        pass.Bind(Renderer_BindingsUav::tex,   tex_raw);
        pass.Dispatch(tex_raw, GetResolutionScale());

        // temporal accumulation into the history with variance estimation
        pass.Shader(Renderer_Shader::ssao_temporal_c);
        pass.Bind(Renderer_BindingsSrv::tex,  tex_raw);
        pass.Bind(Renderer_BindingsSrv::tex2, tex_history_read);
        pass.Bind(Renderer_BindingsSrv::tex3, tex_meta_read);
        if (RHI_Texture* tex_normal_prev = GetRenderTarget(Renderer_RenderTarget::gbuffer_normal_previous))
        {
            pass.Bind(Renderer_BindingsSrv::gbuffer_normal_previous, tex_normal_prev);
        }
        pass.Bind(Renderer_BindingsUav::tex,  tex_history_write);
        pass.Bind(Renderer_BindingsUav::tex2, tex_meta_write);
        // history resets on the first frame or after rt recreate, a secondary view has none of its own,
        // it only writes the slot the primary overwrites next, so the primary's history survives it
        const bool secondary_view = IsSecondaryViewActive();
        pass.Set(pass_ssao::reset_history, !m_pass_state.ssao_history.valid || secondary_view);
        pass.Dispatch(tex_history_write, GetResolutionScale());

        // 3-pass variance-guided edge-stopping a-trous wavelet denoise (step 1 -> 2 -> 4, 15x15 effective support)
        // ping-pongs through tex_ssao and tex_raw without disturbing tex_history_write for next frame
        pass.Shader(Renderer_Shader::ssao_denoise_c);
        pass.Bind(Renderer_BindingsSrv::tex2, tex_meta_write);

        pass.Bind(Renderer_BindingsSrv::tex, tex_history_write);
        pass.Bind(Renderer_BindingsUav::tex, tex_ssao);
        pass.Set(pass_ssao::step_size,  1u);
        pass.Set(pass_ssao::final_pass, false);
        pass.Dispatch(tex_ssao, GetResolutionScale());

        pass.Bind(Renderer_BindingsSrv::tex, tex_ssao);
        pass.Bind(Renderer_BindingsUav::tex, tex_raw);
        pass.Set(pass_ssao::step_size,  2u);
        pass.Set(pass_ssao::final_pass, false);
        pass.Dispatch(tex_raw, GetResolutionScale());

        pass.Bind(Renderer_BindingsSrv::tex, tex_raw);
        pass.Bind(Renderer_BindingsUav::tex, tex_ssao);
        pass.Set(pass_ssao::step_size,  4u);
        pass.Set(pass_ssao::final_pass, true);
        pass.Dispatch(tex_ssao, GetResolutionScale());

        if (!secondary_view)
        {
            m_pass_state.ssao_history.Advance();
        }
    }

    void Renderer::Pass_PostProcess_Color(RHI_Texture*& tex_in, RHI_Texture*& tex_out, uint32_t eye_layer)
    {
        RHI_Texture* rt_frame_output = GetRenderTarget(Renderer_RenderTarget::frame_output);

        // the eyes do their own focusing and head motion would smear the whole view, so the hmd gets neither
        const bool xr_stereo = IsStereoView();

        // Air/water transport and the displaced waterline are resolved before upscaling.
        if (cvar_depth_of_field.GetValueAs<bool>() && !xr_stereo)
        {
            RHI_Texture* tex_dof_focus          = GetRenderTarget(Renderer_RenderTarget::dof_focus);
            RHI_Texture* tex_dof_focus_previous = GetRenderTarget(Renderer_RenderTarget::dof_focus_previous);
            const bool update_focus_history =
                tex_dof_focus &&
                tex_dof_focus_previous &&
                !IsSecondaryViewActive() &&
                (
                    eye_layer == rhi_all_mips ||
                    eye_layer == 0
                );

            {
                RenderPass pass("depth_of_field_focus", Renderer_Shader::depth_of_field_focus_c);
                pass.Set(pass_depth_of_field::focus_distance, m_frame_packet.valid ? m_frame_packet.camera_focus_distance : 0.0f);
                pass.CommonTextures(eye_layer);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_dof_focus_previous);
                pass.Bind(Renderer_BindingsUav::tex2, tex_dof_focus);
                pass.Dispatch(1, 1, 1);
            }

            bool ready = tex_dof_focus != nullptr;
            for (Renderer_Shader kernel : { Renderer_Shader::depth_of_field_prefilter_c, Renderer_Shader::depth_of_field_mip_c, Renderer_Shader::depth_of_field_tile_c, Renderer_Shader::depth_of_field_gather_c, Renderer_Shader::depth_of_field_c })
            {
                RHI_Shader* shader = GetShader(kernel);
                ready              = ready && shader && shader->IsCompiled();
            }
            if (ready)
            {
                constexpr uint32_t tile_size = 16; // TILE_SIZE in depth_of_field.hlsl
                constexpr uint32_t mip_count = 5;
                const uint32_t width         = max(tex_out->GetWidth() / 2, 1u << (mip_count - 1));
                const uint32_t height        = max(tex_out->GetHeight() / 2, 1u << (mip_count - 1));
                const uint32_t tiles_x       = (width + tile_size - 1) / tile_size;
                const uint32_t tiles_y       = (height + tile_size - 1) / tile_size;
                auto target = [&](const Renderer_RenderTarget rt, const uint32_t w, const uint32_t h, const uint32_t mips, const RHI_Format format, const char* name)
                {
                    auto& texture = GetRenderTargets()[static_cast<uint32_t>(rt)];
                    if (!texture || texture->GetWidth() != w || texture->GetHeight() != h)
                    {
                        texture = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, w, h, 1, mips, format, RHI_Texture_Uav | RHI_Texture_Srv | (mips > 1 ? RHI_Texture_PerMipViews : 0), name);
                    }
                    return texture.get();
                };
                RHI_Texture* tex_color      = target(Renderer_RenderTarget::dof_color, width, height, mip_count, RHI_Format::R16G16B16A16_Float, "dof_color");
                RHI_Texture* tex_coc        = target(Renderer_RenderTarget::dof_coc, width, height, mip_count, RHI_Format::R16_Float, "dof_coc");
                RHI_Texture* tex_tile       = target(Renderer_RenderTarget::dof_tile, tiles_x, tiles_y, 1, RHI_Format::R16G16_Float, "dof_tile");
                RHI_Texture* tex_dilated    = target(Renderer_RenderTarget::dof_tile_dilated, tiles_x, tiles_y, 1, RHI_Format::R16G16_Float, "dof_tile_dilated");
                RHI_Texture* tex_background = target(Renderer_RenderTarget::dof_background, width, height, 1, RHI_Format::R16G16B16A16_Float, "dof_background");
                RHI_Texture* tex_foreground = target(Renderer_RenderTarget::dof_foreground, width, height, 1, RHI_Format::R16G16B16A16_Float, "dof_foreground");

                auto set_lens = [&](RenderPass& pass)
                {
                    pass.Set(pass_depth_of_field::aperture, m_frame_packet.valid ? m_frame_packet.camera_aperture : Renderer::GetViewCamera()->GetAperture());
                    pass.Set(pass_depth_of_field::blades, cvar_depth_of_field_blades.GetValue());
                    pass.Set(pass_depth_of_field::squeeze, clamp(cvar_depth_of_field_squeeze.GetValue(), 1.0f, 2.0f));
                    pass.Set(pass_depth_of_field::strength, clamp(cvar_depth_of_field.GetValue(), 0.0f, 8.0f));
                    pass.Set(pass_depth_of_field::photo, m_frame_packet.photo_mode != PhotoMotion::Mode::Live ? 1u : 0u);
                };
                {
                    RenderPass pass("depth_of_field_prefilter", Renderer_Shader::depth_of_field_prefilter_c);
                    pass.CommonTextures(eye_layer);
                    set_lens(pass);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_in);
                    pass.Bind(Renderer_BindingsSrv::tex6, tex_dof_focus);
                    pass.Bind(Renderer_BindingsUav::tex, tex_color, 0, 1);
                    pass.Bind(Renderer_BindingsUav::tex2, tex_coc, 0, 1);
                    pass.Dispatch((width + 7) / 8, (height + 7) / 8, 1);
                }
                {
                    RenderPass pass("depth_of_field_mips", Renderer_Shader::depth_of_field_mip_c);
                    for (uint32_t mip = 1; mip < mip_count; mip++)
                    {
                        pass.Bind(Renderer_BindingsSrv::tex, tex_color, mip - 1, 1);
                        pass.Bind(Renderer_BindingsSrv::tex2, tex_coc, mip - 1, 1);
                        pass.Bind(Renderer_BindingsUav::tex, tex_color, mip, 1);
                        pass.Bind(Renderer_BindingsUav::tex2, tex_coc, mip, 1);
                        pass.Dispatch(((width >> mip) + 7) / 8, ((height >> mip) + 7) / 8, 1);
                    }
                }
                {
                    RenderPass pass("depth_of_field_tiles", Renderer_Shader::depth_of_field_tile_c);
                    pass.Set(pass_depth_of_field::dilate, 0u);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_coc, 0, 1);
                    pass.Bind(Renderer_BindingsUav::tex, tex_tile);
                    pass.Dispatch((tiles_x + 7) / 8, (tiles_y + 7) / 8, 1);
                    // COC_MAX of the height is the furthest any blur reaches
                    pass.Set(pass_depth_of_field::dilate, static_cast<uint32_t>(ceil(0.06f * height / tile_size)) + 1u);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_tile);
                    pass.Bind(Renderer_BindingsUav::tex, tex_dilated);
                    pass.Dispatch((tiles_x + 7) / 8, (tiles_y + 7) / 8, 1);
                }
                {
                    RenderPass pass("depth_of_field_gather", Renderer_Shader::depth_of_field_gather_c);
                    set_lens(pass);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_color);
                    pass.Bind(Renderer_BindingsSrv::tex2, tex_coc);
                    pass.Bind(Renderer_BindingsSrv::tex3, tex_dilated);
                    pass.Bind(Renderer_BindingsUav::tex, tex_background);
                    pass.Bind(Renderer_BindingsUav::tex2, tex_foreground);
                    pass.Dispatch((width + 7) / 8, (height + 7) / 8, 1);
                }
                {
                    RenderPass pass("depth_of_field", Renderer_Shader::depth_of_field_c);
                    pass.CommonTextures(eye_layer);
                    set_lens(pass);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_in);
                    pass.Bind(Renderer_BindingsSrv::tex2, tex_background);
                    pass.Bind(Renderer_BindingsSrv::tex3, tex_foreground);
                    pass.Bind(Renderer_BindingsSrv::tex6, tex_dof_focus);
                    pass.Bind(Renderer_BindingsUav::tex, tex_out);
                    pass.Dispatch(tex_out);
                }
                swap(tex_in, tex_out);
            }

            if (update_focus_history)
            {
                RHI_CommandList::Blit(tex_dof_focus, tex_dof_focus_previous, false);
            }
        }

        // a photo of the paused game chooses its own blur, whatever the setting for driving says
        const PhotoMotion::Mode photo_mode = m_frame_packet.photo_mode;
        const bool live_blur               = photo_mode == PhotoMotion::Mode::Live;
        if ((live_blur ? cvar_motion_blur.GetValueAs<bool>() : photo_mode >= PhotoMotion::Mode::Wheels) && !xr_stereo && (live_blur || !IsSecondaryViewActive()))
        {
            {
                RenderPass pass("motion_blur", Renderer_Shader::motion_blur_c);
                pass.CommonTextures(eye_layer);
                pass.Bind(Renderer_BindingsSrv::tex, tex_in);
                pass.Bind(Renderer_BindingsUav::tex, tex_out);
                // a secondary view never runs the cloud passes, its velocity lives in the gbuffer
                const bool use_cloud_velocity = m_pass_state.cloud_history.valid && !IsSecondaryViewActive();
                pass.Bind(Renderer_BindingsSrv::gbuffer_velocity, use_cloud_velocity ? Renderer_RenderTarget::cloud_velocity : Renderer_RenderTarget::gbuffer_velocity, rhi_all_mips, 0, eye_layer);
                // mode 2 enables the radial mask debug view
                const float shutter = m_frame_packet.valid ? m_frame_packet.camera_shutter_speed : Renderer::GetViewCamera()->GetShutterSpeed();
                pass.Set(pass_motion_blur::shutter_speed, live_blur ? shutter : m_frame_packet.photo_shutter);
                pass.Set(pass_motion_blur::mode, cvar_motion_blur.GetValue());
                pass.Set(pass_motion_blur::photo_frame_time, live_blur ? 0.0f : PhotoMotion::frame_time);
                pass.Dispatch(tex_out);
            }
            swap(tex_in, tex_out);

            // the wheels are blurred where they stand, now the cars or the world travel
            const vector<uint32_t>& upload = m_frame_packet.photo_upload;
            RHI_Shader* photo_shader       = GetShader(Renderer_Shader::photo_motion_c);
            RHI_Shader* surface_shader     = GetShader(Renderer_Shader::photo_surface_c);
            if (!upload.empty() && photo_shader && photo_shader->IsCompiled() && surface_shader && surface_shader->IsCompiled())
            {
                auto& buffer = m_pass_state.photo_motion;
                const uint32_t rows = static_cast<uint32_t>(upload.size() / 4);
                if (!buffer || buffer->GetObjectSize() < upload.size() * sizeof(uint32_t))
                {
                    buffer = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 16, max(rows, 8192u), nullptr, false, "photo_motion");
                }

                Pass_PhotoGlass();

                bool created = false;
                auto target  = [&created](const Renderer_RenderTarget rt, const RHI_Texture* like, const RHI_Format format, const char* name)
                {
                    auto& texture = GetRenderTargets()[static_cast<uint32_t>(rt)];
                    if (!texture || texture->GetWidth() != like->GetWidth() || texture->GetHeight() != like->GetHeight())
                    {
                        texture = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, like->GetWidth(), like->GetHeight(), 1, 1, format, RHI_Texture_Uav | RHI_Texture_Srv, name);
                        created = true;
                    }
                    return texture.get();
                };
                RHI_Texture* tex_surface = target(Renderer_RenderTarget::photo_surface, GetRenderTarget(Renderer_RenderTarget::gbuffer_depth), RHI_Format::R32G32_Float, "photo_surface");
                created                  = false;
                RHI_Texture* tex_history = target(Renderer_RenderTarget::photo_history, tex_out, RHI_Format::R32G32B32A32_Float, "photo_history");

                // Another view or shutter starts it over, other light only has to be caught up with. The camera glides to a stop,
                // so what moves less than a quarter of a pixel does not count.
                uint64_t view = m_frame_packet.photo_body_count;
                auto add      = [&view](const float value, const float scale)
                {
                    view = rhi_hash_combine(view, static_cast<uint64_t>(llround(static_cast<double>(value) * scale)));
                };
                for (size_t i = 0; i < upload.size() - m_frame_packet.photo_id_count; i++)
                {
                    float value;
                    memcpy(&value, &upload[i], sizeof(value));
                    add(value, 1000.0f);
                }
                for (uint32_t i = 0; i < 16; i++)
                {
                    // the upload is relative to the camera, so its position is in there already
                    if (i % 4 != 3)
                    {
                        add(m_frame_packet.camera_view.Data()[i], 8192.0f);
                    }
                    add(m_frame_packet.camera_projection.Data()[i], 8192.0f);
                }
                for (float value : { m_frame_packet.photo_shutter, m_frame_packet.camera_aperture, m_frame_packet.camera_focus_distance, cvar_depth_of_field.GetValue(), cvar_depth_of_field_blades.GetValue(), cvar_depth_of_field_squeeze.GetValue() })
                {
                    view = rhi_hash_combine(view, std::hash<float>{}(value));
                }
                uint64_t scene = 0;
                for (float value : { m_frame_packet.sun_direction.x, m_frame_packet.sun_direction.y, m_frame_packet.sun_direction.z, m_frame_packet.sun_intensity, cvar_mist_density.GetValue(), cvar_mist_height.GetValue(), cvar_ground_mist.GetValue() })
                {
                    scene = rhi_hash_combine(scene, std::hash<float>{}(value));
                }
                PassState::PhotoHistory& history = m_pass_state.photo_history;
                if (created || history.view != view)
                {
                    history.frames = 0;
                }
                else if (history.scene != scene || m_frame_packet.photo_touched)
                {
                    history.frames = min(history.frames, 8u);
                }
                history.view  = view;
                history.scene = scene;

                const uint64_t bytes          = upload.size() * sizeof(uint32_t);
                constexpr uint64_t chunk_size = 65536;
                for (uint64_t offset = 0; offset < bytes; offset += chunk_size)
                {
                    RHI_CommandList::UpdateBuffer(buffer.get(), offset, min(chunk_size, bytes - offset), reinterpret_cast<const uint8_t*>(upload.data()) + offset, false);
                }

                // which body every pixel shows
                {
                    RenderPass pass("photo_surface", Renderer_Shader::photo_surface_c);
                    pass.CommonTextures(eye_layer);
                    pass.Bind("photo_motion", buffer.get());
                    pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::photo_glass);
                    pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::photo_glass_depth);
                    pass.Bind(Renderer_BindingsSrv::gbuffer_velocity, Renderer_RenderTarget::gbuffer_velocity, rhi_all_mips, 0, eye_layer);
                    pass.Bind(Renderer_BindingsUav::tex, tex_surface);
                    pass.Set(pass_photo_motion::id_count, m_frame_packet.photo_id_count);
                    pass.Dispatch(tex_surface, GetResolutionScale());
                }

                RenderPass pass("photo_motion", Renderer_Shader::photo_motion_c);
                pass.CommonTextures(eye_layer);
                pass.Bind("photo_motion", buffer.get());
                pass.Bind(Renderer_BindingsSrv::tex, tex_in);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_surface);
                pass.Bind(Renderer_BindingsUav::tex, tex_out);
                pass.Bind(Renderer_BindingsUav::tex2, tex_history);
                pass.Bind(Renderer_BindingsSrv::gbuffer_velocity, Renderer_RenderTarget::gbuffer_velocity, rhi_all_mips, 0, eye_layer);
                pass.Set(pass_photo_motion::shutter, m_frame_packet.photo_shutter);
                pass.Set(pass_photo_motion::body_count, m_frame_packet.photo_body_count);
                pass.Set(pass_photo_motion::id_count, m_frame_packet.photo_id_count);
                pass.Set(pass_photo_motion::history, history.frames);
                pass.Dispatch((tex_out->GetWidth() + 15) / 16, (tex_out->GetHeight() + 15) / 16, 1); // a thread looks after two by two pixels
                history.frames++;
                swap(tex_in, tex_out);
            }
        }
        // only a photo needs them, the history alone is four floats a pixel
        if (live_blur && !IsSecondaryViewActive())
        {
            GetRenderTargets()[static_cast<uint32_t>(Renderer_RenderTarget::photo_history)] = nullptr;
            GetRenderTargets()[static_cast<uint32_t>(Renderer_RenderTarget::photo_surface)] = nullptr;
        }

        // the drops sit on the lens itself, the scene's focus and motion blur never reach them, the bloom does
        bool lens_ready = true;
        for (Renderer_Shader kernel : { Renderer_Shader::lens_rain_c, Renderer_Shader::blur_lens_c, Renderer_Shader::lens_rain_composite_c, Renderer_Shader::lens_drops_c })
        {
            RHI_Shader* shader = GetShader(kernel);
            lens_ready         = lens_ready && shader && shader->IsCompiled();
        }
        if (lens_ready && Renderer::view().frame.lens_rain.x > 0.0f && !xr_stereo && !IsSecondaryViewActive())
        {
            // Bloom fully rewrites mip zero later in this pass. Borrow it for the horizontal defocus.
            RHI_Texture* lens_scratch = GetRenderTarget(Renderer_RenderTarget::bloom);
            auto& layer = GetRenderTargets()[static_cast<uint32_t>(Renderer_RenderTarget::lens_rain_layer)];
            if (!layer)
            {
                layer = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, lens_scratch->GetWidth(), lens_scratch->GetHeight(), 1, 1,
                    RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv, "lens_rain_layer");
            }
            RHI_Texture* lens_layer = layer.get();
            RHI_Buffer* lens_drops = GetBuffer(Renderer_Buffer::LensDrops);
            RHI_Buffer* lens_state = GetBuffer(Renderer_Buffer::LensState);

            // a drop sees a wide field through a tiny cap, each of its pixels gathers many of the scene's, the mips integrate them so small bright lights keep their energy
            if (!tex_in->HasPerMipViews() && tex_out->HasPerMipViews())
            {
                RHI_CommandList::Blit(tex_in, tex_out, false);
                swap(tex_in, tex_out);
            }
            if (tex_in->HasPerMipViews() && tex_in->GetMipCount() > 1)
            {
                Pass_Downscale(tex_in, Renderer_DownsampleFilter::Average);
            }

            // the step, every kernel runs over a fixed span and reads its counts on the gpu
            {
                RenderPass pass("lens_drops", Renderer_Shader::lens_drops_c);
                const uint32_t spawn_count = static_cast<uint32_t>(Renderer::view().frame.lens_spawn.x + Renderer::view().frame.lens_spawn.y);
                const uint32_t span        = max(LENS_DROPS_MAX, LENS_GRID_WIDTH * LENS_GRID_HEIGHT);
                const pair<uint32_t, uint32_t> phases[] =
                {
                    { pass_lens_drops::clear_grid, span },
                    { pass_lens_drops::simulate,   LENS_DROPS_MAX },
                    { pass_lens_drops::spawn,      spawn_count },
                    { pass_lens_drops::insert,     LENS_DROPS_MAX },
                    { pass_lens_drops::target,     LENS_DROPS_MAX },
                    { pass_lens_drops::merge,      LENS_DROPS_MAX },
                    { pass_lens_drops::lights,     LENS_LIGHTS_X * LENS_LIGHTS_Y }
                };
                for (const auto& [phase, threads] : phases)
                {
                    if (threads == 0)
                    {
                        continue;
                    }

                    pass.Set(pass_lens_drops::phase, phase);
                    pass.Bind("lens_drops", lens_drops);
                    pass.Bind("lens_state", lens_state);
                    pass.Bind(Renderer_BindingsSrv::tex, tex_in);
                    pass.Dispatch((threads + 63) / 64, 1, 1);
                }
            }

            // the water as it would look in focus, then spread over the circle of confusion the way the camera sees it, the car is what it focuses on
            Pass_Compute("lens_rain", Renderer_Shader::lens_rain_c, tex_in, lens_layer, [&](RenderPass& pass)
            {
                pass.Bind("lens_drops", lens_drops);
                pass.Bind("lens_state", lens_state);
            });
            {
                RenderPass pass("lens_rain_defocus", Renderer_Shader::blur_lens_c);
                pass.Set(pass_blur::vertical, false);
                pass.Bind(Renderer_BindingsSrv::tex, lens_layer);
                pass.Bind(Renderer_BindingsUav::tex, lens_scratch, 0, 1);
                pass.Dispatch(lens_layer);
                pass.Set(pass_blur::vertical, true);
                pass.Bind(Renderer_BindingsSrv::tex, lens_scratch, 0, 1);
                pass.Bind(Renderer_BindingsUav::tex, lens_layer);
                pass.Dispatch(lens_layer);
            }
            Pass_Compute("lens_rain_composite", Renderer_Shader::lens_rain_composite_c, tex_in, tex_out, [&](RenderPass& pass)
            {
                pass.Bind(Renderer_BindingsSrv::tex2, lens_layer);
            });
            swap(tex_in, tex_out);
        }

        const bool auto_exposure_enabled = m_frame_packet.valid
            ? m_frame_packet.camera_auto_exposure_enabled
            : (Renderer::GetViewCamera() && Renderer::GetViewCamera()->GetExposureMode() == CameraExposureMode::automatic);
        if (auto_exposure_enabled)
        {
            Pass_AutoExposure(tex_in, GetRenderTarget(Renderer_RenderTarget::gbuffer_depth), eye_layer);
        }

        RHI_Shader* bloom_downsample = GetShader(Renderer_Shader::bloom_downsample_c);
        RHI_Shader* bloom_upsample   = GetShader(Renderer_Shader::bloom_upsample_c);
        if (cvar_bloom.GetValueAs<bool>() && bloom_downsample && bloom_downsample->IsCompiled() && bloom_upsample && bloom_upsample->IsCompiled())
        {
            Pass_Bloom(tex_in, tex_out);
            swap(tex_in, tex_out);
        }

        RHI_Texture* tex_pre_tonemap = tex_in;

        // the hmd is sdr and its srgb swapchain encodes on write, so the eyes stay linear sdr,
        // the desktop mirror and the vr screenshot encode for their own targets
        // Asset previews are sampled as sRGB by the UI and saved as SDR.
        const bool force_sdr = xr_stereo || IsSecondaryViewActive();
        Pass_Tonemap(tex_in, tex_out, force_sdr, xr_stereo);
        swap(tex_in, tex_out);

        // vr captures after both eyes from the stereo buffer, mid eye would race the right eye overwrite
        if (!xr_stereo)
        {
            Pass_Screenshot(tex_pre_tonemap);
        }

        Pass_PostProcess_DisplayEffects(tex_in, tex_out, !force_sdr, force_sdr);

        if (tex_in != rt_frame_output)
        {
            RHI_CommandList::Copy(tex_in, rt_frame_output, false);
        }
    }

    void Renderer::Pass_PostProcess_DisplayEffects(RHI_Texture*& tex_in, RHI_Texture*& tex_out, bool apply_dithering, bool force_sdr)
    {
        auto run_effect = [&](const char* name, Renderer_Shader shader, auto setup)
        {
            Pass_Compute(name, shader, tex_in, tex_out, setup);
            swap(tex_in, tex_out);
        };

        if (cvar_sharpness.GetValueAs<bool>())
        {
            run_effect("sharpening", Renderer_Shader::ffx_cas_c, [&](RenderPass& pass)
            {
                pass.Set(pass_cas::sharpness, cvar_sharpness.GetValue());
            });
        }

        if (cvar_film_grain.GetValueAs<bool>())
        {
            run_effect("film_grain", Renderer_Shader::film_grain_c, [&](RenderPass& pass)
            {
                pass.Set(pass_film_grain::iso, m_frame_packet.valid ? m_frame_packet.camera_iso : Renderer::GetViewCamera()->GetIso());
            });
        }

        if (cvar_chromatic_aberration.GetValueAs<bool>())
        {
            run_effect("chromatic_aberration", Renderer_Shader::chromatic_aberration_c, [&](RenderPass& pass)
            {
                pass.Set(pass_chromatic_aberration::aperture, m_frame_packet.valid ? m_frame_packet.camera_aperture : Renderer::GetViewCamera()->GetAperture());
            });
        }

        if (cvar_vhs.GetValueAs<bool>())
        {
            run_effect("vhs", Renderer_Shader::vhs_c, [&](RenderPass& pass)
            {
                pass.Set(pass_vhs::force_sdr, force_sdr);
            });
        }

        // asset previews and the headset never show the sequencer's overlay
        const bool cinematic_drawn = (cinematic.fade > 0.0f || cinematic.aspect > 0.0f) && !IsSecondaryViewActive() && !IsStereoView();
        if (!IsSecondaryViewActive() && !IsStereoView())
        {
            RHI_FrameGeneration::SetLetterbox(cinematic_drawn ? cinematic.aspect : 0.0f);
        }
        if (cinematic_drawn)
        {
            run_effect("cinematic", Renderer_Shader::cinematic_c, [&](RenderPass& pass)
            {
                pass.Set(pass_cinematic::fade, cinematic.fade);
                pass.Set(pass_cinematic::fade_color, cinematic.color);
                pass.Set(pass_cinematic::letterbox, cinematic.aspect);
                pass.Set(pass_cinematic::force_sdr, force_sdr);
            });
        }

        // last, so nothing filters the noise before the swapchain rounds, and only when the frame is blitted to the swapchain
        // as is, the ui draws the frame at the viewport's size and dithers it there, per swapchain pixel
        if (apply_dithering && m_present_in_renderer && cvar_dithering.GetValueAs<bool>())
        {
            run_effect("dithering", Renderer_Shader::dithering_c, [&](RenderPass& pass)
            {
                pass.Bind(Renderer_BindingsSrv::tex2, Renderer_StandardTexture::Noise_blue);
            });
        }
    }

    void Renderer::Pass_PostProcess_EditorOverlays(RHI_Texture* tex_out)
    {
        Pass_Grid   (tex_out);
        Pass_DebugTriangles(tex_out);
        Pass_Lines  (tex_out);
        Pass_Outline(tex_out);
        Pass_Icons  (tex_out);
    }

    void Renderer::Pass_PostProcess(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        RHI_Texture* rt_frame_output = GetRenderTarget(Renderer_RenderTarget::frame_output);
        RHI_Texture* tex_in          = rt_frame_output;
        RHI_Texture* tex_out         = GetRenderTarget(Renderer_RenderTarget::frame_output_2);

        RHI_CommandList::BeginMarker("post_process");
        Pass_PostProcess_Color(tex_in, tex_out, eye_layer);
        // grid, lines, icons and editor overlays stay on the desktop mirror, not in the hmd or in an asset preview
        if (!(IsStereoView()) && !IsSecondaryViewActive())
        {
            RHI_FrameGeneration::CaptureScene(rt_frame_output);
            if (!state().clean_view)
                Pass_PostProcess_EditorOverlays(rt_frame_output);
        }
        RHI_CommandList::EndMarker();
    }

    void Renderer::Pass_Bloom(RHI_Texture* tex_in, RHI_Texture* tex_out)
    {
        RHI_Texture* pyramid = GetRenderTarget(Renderer_RenderTarget::bloom);
        const uint32_t mip_count = pyramid->GetMipCount();
        // Post-effect parity can leave the single-mip frame_output_2 as input.
        // It has a full SRV but no per-mip SRV; explicitly requesting mip zero
        // supplies no valid view. Bloom always samples level zero.
        const uint32_t input_mip = tex_in->HasPerMipViews() ? 0 : rhi_all_mips;
        const uint32_t input_mip_range = tex_in->HasPerMipViews() ? 1 : 0;
        // Establish a named pass: automatic exposure ends its pass immediately
        // before bloom. A timing marker alone leaves the pending pipeline unnamed
        // and prevents SetShader from replacing the previous compute pipeline.
        RenderPass pass("bloom");
        auto dispatch_mip = [&](uint32_t mip)
        {
            const uint32_t width  = max(1u, pyramid->GetWidth() >> mip);
            const uint32_t height = max(1u, pyramid->GetHeight() >> mip);
            pass.Dispatch((width + 7) / 8, (height + 7) / 8);
        };

        RHI_CommandList::BeginMarker("bloom_prefilter");
        {
            pass.Shader(Renderer_Shader::bloom_downsample_c, "bloom_prefilter");
            pass.Set(pass_bloom::phase, pass_bloom::prefilter);
            pass.Bind("tex_effective_exposure", Renderer_RenderTarget::auto_exposure);
            pass.Bind(Renderer_BindingsSrv::tex, tex_in, input_mip, input_mip_range);
            pass.Bind(Renderer_BindingsUav::tex, pyramid, 0, 1);
            dispatch_mip(0);
        }
        RHI_CommandList::EndMarker();

        // Every 2:1 reduction uses the overlapping bloom filter. Generic mip
        // generation is a box reduction and exposes its grid under motion.
        // Explicit, disjoint per-mip views let the RHI track each dependency.
        RHI_CommandList::BeginMarker("bloom_downsample");
        {
            pass.Shader(Renderer_Shader::bloom_downsample_c, "bloom_downsample");
            pass.Set(pass_bloom::phase, pass_bloom::downsample);
            for (uint32_t mip = 1; mip < mip_count; mip++)
            {
                pass.Bind(Renderer_BindingsSrv::tex, pyramid, mip - 1, 1);
                pass.Bind(Renderer_BindingsUav::tex, pyramid, mip, 1);
                dispatch_mip(mip);
            }
        }
        RHI_CommandList::EndMarker();

        RHI_CommandList::BeginMarker("bloom_reconstruct");
        {
            pass.Shader(Renderer_Shader::bloom_upsample_c, "bloom_reconstruct");
            pass.Set(pass_bloom::phase, pass_bloom::reconstruct);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_in, input_mip, input_mip_range);
            // Each octave holds scatter times the light of the finer one. The weight is the
            // share of all wider octaves, so the widest gets its own part and not the whole rest.
            const float scatter = clamp(cvar_bloom_scatter.GetValue(), 0.05f, 0.95f);
            float wider = 0.0f;
            for (uint32_t mip = mip_count - 1; mip > 0; mip--)
            {
                wider = scatter * (1.0f + wider);
                pass.Set(pass_bloom::weight, wider / (1.0f + wider));
                // Each thread reads/writes only its own high-resolution texel;
                // all filtered reads are from the completed, separate lower mip.
                pass.Bind(Renderer_BindingsSrv::tex, pyramid, mip, 1);
                pass.Bind(Renderer_BindingsUav::tex, pyramid, mip - 1, 1);
                dispatch_mip(mip - 1);
            }
        }
        RHI_CommandList::EndMarker();

        RHI_CommandList::BeginMarker("bloom_composite");
        {
            // At unit intensity about 4% of the scene's energy moves into the halo.
            const float weight = 1.0f - exp2(-0.06f * max(cvar_bloom.GetValue(), 0.0f));
            pass.Shader(Renderer_Shader::bloom_upsample_c, "bloom_composite");
            pass.Set(pass_bloom::phase, pass_bloom::composite);
            pass.Set(pass_bloom::weight, weight);
            pass.Bind(Renderer_BindingsSrv::tex, pyramid, 0, 1);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_in, input_mip, input_mip_range);
            pass.Bind(Renderer_BindingsUav::tex,  tex_out);
            pass.Dispatch(tex_out);
        }
        RHI_CommandList::EndMarker();
    }

    void Renderer::Pass_Tonemap(RHI_Texture* tex_in, RHI_Texture* tex_out, bool force_sdr, bool output_linear)
    {
        RenderPass pass("tonemap", Renderer_Shader::output_c);
        pass.Set(pass_output::tonemapping, cvar_tonemapping.GetValueAs<uint32_t>());
        pass.Set(pass_output::force_sdr, force_sdr);
        pass.Set(pass_output::output_linear, output_linear);
        pass.Set(pass_output::local_exposure, view().frame.camera_exposure_mode > 0.5f ? view().exposure.local_strength : 0.0f);
        pass.Bind(Renderer_BindingsSrv::tex3d, Renderer_RenderTarget::local_exposure);

        // Balance in linear RGB. Normalize the gains so adjusting white balance
        // keeps the luminance of grey fixed, independently of the camera meter.
        const float warmth = clamp(grade_warmth.GetValue(), -1.0f, 1.0f);
        const float tint   = clamp(grade_tint.GetValue(), -1.0f, 1.0f);
        const Vector3 gains(exp2f(warmth), exp2f(-tint), exp2f(-warmth));
        const float grey = 0.2126f * gains.x + 0.7152f * gains.y + 0.0722f * gains.z;
        pass.Set(pass_output::white_balance, gains * (exp2f(clamp(grade_exposure.GetValue(), -4.0f, 4.0f)) / grey));
        pass.Set(pass_output::grade, Vector3(
            clamp(grade_contrast.GetValue(), -0.5f, 0.5f),
            clamp(grade_highlights.GetValue(), -0.75f, 0.75f),
            clamp(grade_saturation.GetValue(), 0.0f, 2.0f)
        ));
        pass.Bind("tex_effective_exposure", Renderer_RenderTarget::auto_exposure);
        pass.Bind(Renderer_BindingsUav::tex, tex_out);
        pass.Bind(Renderer_BindingsSrv::tex, tex_in);
        pass.Dispatch(tex_out);
    }

    static Renderer_RenderTarget get_reactivity_target(const uint32_t slot)
    {
        return slot == 0 ? Renderer_RenderTarget::dlss_reactivity : Renderer_RenderTarget::dlss_reactivity_previous;
    }

    void Renderer::Pass_Upscaler_Reactivity(uint32_t eye_layer)
    {
        RHI_Texture* tex_reactivity = GetRenderTarget(get_reactivity_target(m_pass_state.reactivity_history.Write()));
        RHI_Shader* shader = GetShader(Renderer_Shader::dlss_reactivity_c);
        if (!tex_reactivity || !shader || !shader->IsCompiled())
        {
            return;
        }

        const float reactivity_scale = std::clamp(cvar_dlss_reactivity.GetValue(), 0.0f, 1.0f);
        if (reactivity_scale <= 0.0f)
        {
            if (!m_pass_state.cleared_reactivity)
            {
                RHI_CommandList::ClearTexture(tex_reactivity, Color::standard_black);
                m_pass_state.cleared_reactivity = true;
            }
            return;
        }
        m_pass_state.cleared_reactivity = false;

        RHI_Texture* tex_velocity = GetRenderTarget(
            m_pass_state.cloud_history.valid && !IsSecondaryViewActive() ?
            Renderer_RenderTarget::cloud_velocity :
            Renderer_RenderTarget::gbuffer_velocity
        );
        RHI_Texture* tex_depth_previous = GetRenderTarget(Renderer_RenderTarget::gbuffer_depth_previous);
        if (!tex_velocity || !tex_depth_previous)
        {
            return;
        }

        RHI_Texture* tex_reactivity_prev = (m_pass_state.reactivity_history.valid && !IsSecondaryViewActive())
            ? GetRenderTarget(get_reactivity_target(m_pass_state.reactivity_history.Read()))
            : GetStandardTexture(Renderer_StandardTexture::Black);

        RenderPass pass("upscaler_reactivity", shader);
        pass.CommonTextures(eye_layer);
        pass.Bind(Renderer_BindingsSrv::gbuffer_velocity, tex_velocity, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex3,             tex_depth_previous, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex4,             tex_reactivity_prev);
        pass.Bind(Renderer_BindingsUav::tex,              tex_reactivity);
        pass.Set(pass_dlss_reactivity::scale, reactivity_scale);
        pass.Dispatch(tex_reactivity, GetResolutionScale());
    }

    Renderer_AntiAliasing_Upsampling Renderer::GetActiveUpscaler()
    {
        return active_upscaler.load(memory_order_relaxed);
    }

    void Renderer::Pass_AA_Upscale(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        RHI_Texture* tex_in          = GetRenderTarget(Renderer_RenderTarget::frame_render);
        RHI_Texture* tex_out         = GetRenderTarget(Renderer_RenderTarget::frame_output);
        RHI_Texture* tex_velocity    = GetRenderTarget(m_pass_state.cloud_history.valid && !IsSecondaryViewActive() ? Renderer_RenderTarget::cloud_velocity : Renderer_RenderTarget::gbuffer_velocity);
        RHI_Texture* tex_depth       = GetRenderTarget(Renderer_RenderTarget::gbuffer_depth);
        const float resolution_scale = Renderer::GetResolutionScale();
        const bool is_stereo         = eye_layer != rhi_all_mips;
        Renderer_AntiAliasing_Upsampling method = cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>();

        // a secondary view renders a single isolated frame, a temporal upscaler has no
        // history for it so it resolves as a soft upscale, and its history copy would
        // overwrite the primary camera's history and make the main viewport flicker
        if (IsSecondaryViewActive())
        {
            method = Renderer_AntiAliasing_Upsampling::AA_Off_Upscale_Linear;
        }

        method = RHI_VendorTechnology::UpscalerForFrame(method, is_stereo);
        const bool vendor_upscale = RHI_VendorTechnology::IsVendorUpscaler(method);

        // the frame is radiometric, at night it sits around 1e-4, vendor upscalers round values that small into bands and
        // lose the dim end next to a lamp, so they get the frame in display range with its highlights compressed and their
        // output is brought back, taau works in float and needs neither
        RHI_Shader* shader_exposure = GetShader(Renderer_Shader::upscaler_exposure_c);
        const bool scale_exposure   = vendor_upscale && shader_exposure && shader_exposure->IsCompiled();

        // ray reconstruction averages the noise away here, averaging compressed highlights would darken them
        const bool ray_reconstruction = method == Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss && RHI_VendorTechnology::RayReconstruction_IsActive() &&
            RHI_VendorTechnology::RayReconstruction_PrepareGuides();
        const auto pass_exposure = [&](const char* name, RHI_Texture* texture, const bool inverse, const float scale)
        {
            RenderPass pass(name, shader_exposure);
            pass.CommonTextures(eye_layer);
            pass.Bind(Renderer_BindingsUav::tex, texture);
            pass.Set(pass_upscaler_exposure::inverse, inverse);
            pass.Dispatch(texture, scale);
        };
        if (scale_exposure)
        {
            pass_exposure("upscaler_exposure_in", tex_in, false, resolution_scale);
        }

        auto& history = GetRenderTargets()[static_cast<uint32_t>(Renderer_RenderTarget::taau_history)];
        {
            RenderPass pass("aa_upscale");
            SP_PROFILE_CPU_START("upscale_dispatch");

            RHI_Texture* tex_reactivity = GetRenderTarget(get_reactivity_target(m_pass_state.reactivity_history.Write()));
            bool upscaled = ray_reconstruction && RHI_VendorTechnology::RayReconstruction_Dispatch(tex_in, tex_depth, tex_velocity, tex_out);
            if (vendor_upscale && !upscaled)
            {
                using Result = RHI_VendorTechnology::UpscaleResult;
                const auto result = RHI_VendorTechnology::Upscaler_Dispatch(method, tex_in, tex_depth, tex_velocity, tex_out, tex_reactivity);
                upscaled = result == Result::Success;
                if (!upscaled)
                {
                    method = Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau;
                    if (result == Result::Unavailable)
                        cvar_antialiasing_upsampling.SetValue(static_cast<float>(method));
                    m_taau_reset_history = true;
                }
            }

            if (upscaled)
            {
                // Vendor upscaler already wrote the output above.
            }
            else if (method == Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau &&
                     GetShader(Renderer_Shader::taau_c) && GetShader(Renderer_Shader::taau_c)->IsCompiled())
            {
                // Allocate after vendor dispatch so startup and device fallbacks can use TAAU immediately.
                if (!history)
                {
                    history = make_shared<RHI_Texture>(is_stereo ? RHI_Texture_Type::Type2DArray : RHI_Texture_Type::Type2D,
                        tex_out->GetWidth(), tex_out->GetHeight(), is_stereo ? Xr::eye_count : 1, 1,
                        RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "taau_history");
                    m_taau_reset_history = true;
                }
                RHI_Texture* tex_history = history.get();

                pass.CommonTextures(eye_layer);
                pass.Shader(Renderer_Shader::taau_c, "taau");
                pass.Bind(Renderer_BindingsSrv::gbuffer_velocity, tex_velocity, rhi_all_mips, 0, eye_layer);
                pass.Set(pass_taau::reset_history, m_taau_reset_history);
                pass.Set(pass_taau::write_history, !is_stereo);
                // stereo still needs a valid descriptor although its shader branch skips this write.
                pass.Bind(Renderer_BindingsUav::tex2, Renderer_RenderTarget::frame_output_2);
                pass.Bind(Renderer_BindingsSrv::tex,  tex_history, rhi_all_mips, 0, eye_layer);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_in);
                pass.Bind(Renderer_BindingsSrv::tex4, tex_reactivity);
                pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::gbuffer_depth_previous, rhi_all_mips, 0, eye_layer);
                pass.Bind(Renderer_BindingsUav::tex,  tex_out);
                pass.Dispatch(
                    (tex_out->GetWidth() + TAAU_GROUP_X - 1) / TAAU_GROUP_X,
                    (tex_out->GetHeight() + TAAU_GROUP_Y - 1) / TAAU_GROUP_Y,
                    1
                );

                if (is_stereo)
                {
                    RHI_CommandList::BlitToArrayLayer(tex_out, tex_history, eye_layer);
                    if (eye_layer + 1 >= Xr::eye_count)
                    {
                        m_taau_reset_history = false;
                    }
                }
                else
                {
                    // protect the new history from post-processing; the old history becomes scratch.
                    std::swap(history, GetRenderTargets()[static_cast<uint32_t>(Renderer_RenderTarget::frame_output_2)]);
                    m_taau_reset_history = false;
                }
            }
            else if (method == Renderer_AntiAliasing_Upsampling::AA_Fxaa_Upscale_Linear)
            {
                Pass_Compute("fxaa", Renderer_Shader::fxaa_c, tex_in, tex_out);
            }
            else
            {
                method = Renderer_AntiAliasing_Upsampling::AA_Off_Upscale_Linear;
                RHI_CommandList::Blit(tex_in, tex_out, false, resolution_scale);
            }

            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("frame_generation_prepare");
            // frame generation interpolates the presented frame, so only the primary view feeds it
            if (!is_stereo && !IsSecondaryViewActive() && RHI_FrameGeneration::IsActive())
            {
                RHI_FrameGeneration::Prepare(tex_depth, tex_velocity);
            }

            SP_PROFILE_CPU_END();
        }

        if (scale_exposure)
        {
            pass_exposure("upscaler_exposure_out", tex_out, true, 1.0f);
        }

        if (!IsSecondaryViewActive() && eye_layer != 1)
        {
            // A vendor upscaler can take over a few frames after launch. Let it settle before retiring the fallback.
            if (history && method != Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau)
            {
                m_taau_reset_history = true;
                if (method == GetActiveUpscaler())
                {
                    // The editor's UI snapshot can still reference this texture until the frame is submitted.
                    m_frame_resources[m_frame_resource_index].retired_taau_history = std::move(history);
                }
            }
            active_upscaler.store(method, memory_order_relaxed);
            m_pass_state.reactivity_history.Advance();
        }
    }

    void Renderer::Pass_AutoExposure(RHI_Texture* tex_in, RHI_Texture* depth, uint32_t eye_layer)
    {
        // Resolve from the pre-bloom scene. Both eyes share the meter, but need their own edge locations.
        auto& exposure = view().exposure;
        exposure.local_strength = 0.0f;
        const float strength = clamp(local_exposure.GetValue(), 0.0f, 1.0f);
        if (strength > 0.0f)
        {
            RenderPass grid("local_exposure", Renderer_Shader::local_exposure_c);
            grid.Bind(Renderer_BindingsSrv::tex, tex_in);
            grid.Bind(Renderer_BindingsUav::tex3d, Renderer_RenderTarget::local_exposure);
            grid.Dispatch(exposure_grid::width, exposure_grid::height, 1);
            if (grid.Ready())
            {
                exposure.local_strength = strength;
            }
        }
        if (eye_layer != rhi_all_mips && eye_layer != 0)
        {
            return;
        }

        const float adaptation_speed      = m_frame_packet.valid ? m_frame_packet.camera_auto_exposure_adaptation : Renderer::GetViewCamera()->GetAutoExposureAdaptationSpeed();
        const float exposure_compensation = m_frame_packet.valid ? m_frame_packet.camera_auto_exposure_compensation : Renderer::GetViewCamera()->GetAutoExposureCompensation();
        RenderPass pass("auto_exposure", Renderer_Shader::auto_exposure_c);
        pass.Set(pass_auto_exposure::adaptation_speed, adaptation_speed);
        pass.Set(pass_auto_exposure::exposure_compensation, exposure_compensation);
        pass.Set(pass_auto_exposure::has_depth, depth != nullptr);
        pass.Set(pass_auto_exposure::has_sky_probe, depth && !IsSecondaryViewActive() && m_pass_state.fog_history.valid);
        pass.Bind(Renderer_BindingsSrv::tex,  tex_in);
        pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::auto_exposure_previous);
        // Offline accumulation has no matching raster depth. Bind a valid, unused SRV in that case.
        pass.Bind(Renderer_BindingsSrv::tex3, depth ? depth : tex_in, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::fog_sky_probe);
        pass.Bind("tex_fog_sky_visibility", Renderer_RenderTarget::fog_sky_visibility);
        pass.Bind(Renderer_BindingsUav::tex,  Renderer_RenderTarget::auto_exposure);
        pass.Dispatch(1, 1, 1);
    }

    void Renderer::Pass_Blit(RHI_Texture* tex_in, RHI_Texture* tex_out, const bool gpu_timing /*= true*/)
    {
        // compute blit: vulkan can't blit depth to float, amd uav requires float
        // gpu_timing false emits a marker-only pass so a caller can fold this blit into its own profiler chunk
        RenderPass pass("blit", Renderer_Shader::blit_c, gpu_timing);
        pass.Bind(Renderer_BindingsUav::tex, tex_out);
        pass.Bind(Renderer_BindingsSrv::tex, tex_in);
        pass.Dispatch(tex_out);
    }

    void Renderer::Pass_BlitRestirFallback(RHI_Texture* tex_raw, RHI_Texture* tex_denoised)
    {
        Pass_Blit(tex_raw, tex_denoised);
    }

    void Renderer::Pass_Downscale(RHI_Texture* tex, const Renderer_DownsampleFilter filter)
    {
        // amd fidelityfx spd caps at 4096 and 12 mips per dispatch, chain passes and
        // fall back to a 2x2 reduce for any source mip that still exceeds that size
        SP_ASSERT(tex->HasPerMipViews());
        SP_ASSERT(tex->GetMipCount() > 1);

        RenderPass pass("downscale", false);

        constexpr uint32_t spd_max_size = 4096;
        const uint32_t spd_max_mips     = min(12u, RHI_Device::Caps().max_storage_textures); // the rest go in another pass

        const bool minimum = filter == Renderer_DownsampleFilter::Min;
        const Renderer_Shader shader_spd = minimum ? Renderer_Shader::ffx_spd_min_c : Renderer_Shader::ffx_spd_average_c;

        RHI_Buffer* spd_counter = (RHI_Device::GetBoundQueueType() == RHI_Queue_Type::Compute)
            ? GetBuffer(Renderer_Buffer::SpdCounterCompute)
            : GetBuffer(Renderer_Buffer::SpdCounter);

        uint32_t mip_start       = 0;
        const uint32_t mip_count = tex->GetMipCount();

        while (mip_start + 1 < mip_count)
        {
            const uint32_t width     = max(tex->GetWidth()  >> mip_start, 1u);
            const uint32_t height    = max(tex->GetHeight() >> mip_start, 1u);
            const uint32_t remaining = mip_count - (mip_start + 1);

            // Conservative depth pyramids need exact footprints on odd-sized mips.
            // Use AMD SPD for any leading prefix of strictly-even dimensions (e.g. 3840x2088 -> 1920x1044 -> 960x522 -> 480x261 in one dispatch),
            // then fall back to one-mip exact reduction for odd-sized tail mips.
            uint32_t output_mip_count = min(remaining, spd_max_mips);
            if (minimum)
            {
                uint32_t even_mips = 0;
                uint32_t w = width;
                uint32_t h = height;
                while (even_mips < output_mip_count && (w & 1u) == 0 && (h & 1u) == 0 && w >= 2 && h >= 2)
                {
                    w >>= 1;
                    h >>= 1;
                    ++even_mips;
                }
                output_mip_count = even_mips;
            }

            if (output_mip_count < (minimum ? 2u : 1u) || width > spd_max_size || height > spd_max_size)
            {
                const uint32_t dst_w = max(width  >> 1, 1u);
                const uint32_t dst_h = max(height >> 1, 1u);

                pass.Shader(Renderer_Shader::downsample_one_c, "downscale_one_mip");
                pass.Set(pass_downsample::minimum, minimum);
                pass.Set(pass_downsample::maximum, false); // shares its slot with the spd group count
                pass.Bind(Renderer_BindingsSrv::tex, tex, mip_start, 1);
                pass.Bind(Renderer_BindingsUav::tex, tex, mip_start + 1, 1);
                constexpr uint32_t thread_group = 8;
                pass.Dispatch((dst_w + thread_group - 1) / thread_group, (dst_h + thread_group - 1) / thread_group);

                mip_start++;
                continue;
            }

            const uint32_t thread_group_x = (width  + 63) >> 6;
            const uint32_t thread_group_y = (height + 63) >> 6;

            pass.Shader(shader_spd, "downscale");
            pass.Set(pass_spd::mip_count, output_mip_count);
            pass.Set(pass_spd::work_group_count, thread_group_x * thread_group_y);
            pass.Set(pass_spd::resolution, Vector2(static_cast<float>(width), static_cast<float>(height)));
            pass.Bind(Renderer_BindingsUav::sb_spd, spd_counter);
            pass.Bind(Renderer_BindingsSrv::tex, tex, mip_start, 1);
            pass.Bind(Renderer_BindingsUav::tex_spd, tex, mip_start + 1, output_mip_count);
            pass.Dispatch(thread_group_x, thread_group_y);

            mip_start += output_mip_count;
        }
    }

    void Renderer::Pass_Blur(RHI_Texture* tex_in, RHI_Texture* tex_blur, const float radius, const uint32_t mip /*= rhi_all_mips*/)
    {
        const bool mip_requested            = mip != rhi_all_mips;
        const uint32_t mip_range            = mip_requested ? 1 : 0;
        const uint32_t bit_shift            = mip_requested ? mip : 0;
        const uint32_t width                = tex_in->GetWidth()  >> bit_shift;
        const uint32_t height               = tex_in->GetHeight() >> bit_shift;
        const uint32_t thread_group_count   = 8;
        const uint32_t thread_group_count_x = (width + thread_group_count - 1) / thread_group_count;
        const uint32_t thread_group_count_y = (height + thread_group_count - 1) / thread_group_count;

        SP_ASSERT_MSG(width <= tex_blur->GetWidth() && height <= tex_blur->GetHeight(), "Input texture is larger than the blur scratch buffer");

        RenderPass pass("blur", Renderer_Shader::blur_c, false);
        pass.Set(pass_blur::phase, pass_blur::gaussian);
        pass.Set(pass_blur::radius, radius);

        // horizontal
        pass.Set(pass_blur::vertical, false);
        pass.Bind(Renderer_BindingsSrv::tex, tex_in, mip, mip_range);
        pass.Bind(Renderer_BindingsUav::tex, tex_blur);
        pass.Dispatch(thread_group_count_x, thread_group_count_y);

        // vertical
        pass.Set(pass_blur::vertical, true);
        pass.Bind(Renderer_BindingsSrv::tex, tex_blur);
        pass.Bind(Renderer_BindingsUav::tex, tex_in, mip, mip_range);
        pass.Dispatch(thread_group_count_x, thread_group_count_y);
    }

    namespace Renderer
    {
        namespace
        {
            // the smoke fluid, see particles_fluid.hlsl
            constexpr float particle_fluid_cell_size = 0.14f; // metres, the box comes out about twenty across and under seven tall
            // odd, so the relaxation ends in the texture the projection and the next warm start read
            constexpr uint32_t particle_fluid_pressure_iterations = 7;
            // Stop solving after the residual cloud has dispersed.
            constexpr float particle_fluid_quiet_limit = 7.0f;
            constexpr float particle_fluid_max_step    = 1.0f / 30.0f;
            // matches the record layout in particles_fluid.hlsl
            constexpr uint32_t particle_fluid_box_offset      = 0;
            constexpr uint32_t particle_fluid_wheel_offset    = 16;
            constexpr uint32_t particle_fluid_source_offset   = 32;
            constexpr uint32_t particle_fluid_source_capacity = 24;
            constexpr uint32_t particle_fluid_record_count    = 56;
            static_assert(particle_fluid::box_capacity * 2 <= particle_fluid_wheel_offset - particle_fluid_box_offset);
            static_assert(particle_fluid::wheel_capacity <= particle_fluid_source_offset - particle_fluid_wheel_offset);

            // one emitter as the fluid sees it
            struct ParticleFluidSource
            {
                uint64_t id = 0;
                Vector3 position;
                Vector3 velocity;
                Vector3 color      = Vector3(0.85f, 0.85f, 0.85f);
                float radius       = 0.0f;
                float density_rate = 0.0f; // density times cubic metres per second
                float heat         = 0.0f; // the lift it gives, metres per second squared
                bool tread         = false;
            };

            // steps the air around the watched car by one frame, returns false while the fluid is not running
            bool step_particle_fluid(const vector<ParticleFluidSource>& sources, const float delta_time, RHI_AccelerationStructure* tlas)
            {
                auto& state = m_pass_state.particle_fluid;
                const particle_fluid::Scene& scene = particle_fluid::scene;

                const Renderer_Shader kernels[] =
                {
                    Renderer_Shader::particle_fluid_advect_c,
                    Renderer_Shader::particle_fluid_vorticity_c,
                    Renderer_Shader::particle_fluid_confine_c,
                    Renderer_Shader::particle_fluid_divergence_c,
                    Renderer_Shader::particle_fluid_pressure_c,
                    Renderer_Shader::particle_fluid_project_c
                };
                bool ready = true;
                for (const Renderer_Shader kernel : kernels)
                {
                    RHI_Shader* shader = GetShader(kernel);
                    ready = ready && shader && shader->IsCompiled();
                }

                // a paused game still renders, and the cars in it still report the speed they were frozen at,
                // stepping the air then would blow the smoke along a car that is not going anywhere
                const bool frozen = delta_time <= 0.0f;

                // nothing has fed it for a while, or there is nobody to follow
                if (!frozen)
                {
                    // Integrate exposure so a gust clears suspended smoke without
                    // bringing it back when the wind drops. Skip the extended
                    // calm tail once the car has driven away from its last puff.
                    const auto& wind = Renderer::view().frame.wind;
                    const float speed = sqrtf(wind.x * wind.x + wind.z * wind.z);
                    const float mixing = clamp(0.60f + 0.10f * speed, 0.60f, 1.35f);
                    const float rate = scene.focus_velocity.LengthSquared() > 16.0f ? max(1.0f, mixing) : mixing;
                    state.quiet_time = sources.empty() ? state.quiet_time + delta_time * rate : 0.0f;
                }
                const bool wanted = ready && scene.valid && (!sources.empty() || (state.valid && state.quiet_time < particle_fluid_quiet_limit));
                // Rain shares the moving chassis with smoke. Keep the body records current
                // even when the solver sleeps, without allocating or stepping its grid.
                if (!state.scene)
                {
                    state.scene = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(Sb_ParticleFluidRecord), particle_fluid_record_count, nullptr, false, "particle_fluid_scene");
                }
                array<Sb_ParticleFluidRecord, particle_fluid_record_count> records{};
                for (uint32_t i = 0; i < scene.box_count; ++i)
                {
                    const particle_fluid::Box& box = scene.boxes[i];
                    Sb_ParticleFluidRecord& shape  = records[particle_fluid_box_offset + i * 2];
                    Sb_ParticleFluidRecord& motion = records[particle_fluid_box_offset + i * 2 + 1];
                    shape.a  = Vector4(box.center.x, box.center.y, box.center.z, 0.0f);
                    shape.b  = Vector4(box.right.x, box.right.y, box.right.z, box.extents.x);
                    shape.c  = Vector4(box.up.x, box.up.y, box.up.z, box.extents.y);
                    shape.d  = Vector4(box.forward.x, box.forward.y, box.forward.z, box.extents.z);
                    motion.a = Vector4(box.velocity.x, box.velocity.y, box.velocity.z, 0.0f);
                    motion.b = Vector4(box.angular_velocity.x, box.angular_velocity.y, box.angular_velocity.z, 0.0f);
                    motion.c = Vector4(box.pivot.x, box.pivot.y, box.pivot.z, 0.0f);
                }
                if (scene.box_count && (!wanted || frozen))
                {
                    RHI_CommandList::UpdateBuffer(state.scene.get(), 0, sizeof(Sb_ParticleFluidRecord) * scene.box_count * 2, records.data(), false);
                }
                if (!wanted)
                {
                    state.valid     = false;
                    state.cell_size = 0.0f;
                    state.source_positions.clear();
                    // Allocate the fluid grid when a vehicle comes into focus,
                    // before the first skid needs all nine textures at once.
                    if (!ready || !scene.valid || state.velocity[0])
                        return false;
                }

                const uint32_t flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit;
                const uint32_t width  = renderer_particle_fluid_width;
                const uint32_t height = renderer_particle_fluid_height;
                const uint32_t depth  = renderer_particle_fluid_depth;
                if (!state.velocity[0] || state.velocity[0]->GetWidth() != width)
                {
                    for (uint32_t i = 0; i < 2; ++i)
                    {
                        state.velocity[i] = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, width, height, depth, 1, RHI_Format::R16G16B16A16_Float, flags, i == 0 ? "particle_fluid_velocity_a" : "particle_fluid_velocity_b");
                        state.scalar[i]   = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, width, height, depth, 1, RHI_Format::R16G16B16A16_Float, flags, i == 0 ? "particle_fluid_scalar_a" : "particle_fluid_scalar_b");
                        state.color[i]    = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, width, height, depth, 1, RHI_Format::R8G8B8A8_Unorm,     flags, i == 0 ? "particle_fluid_color_a" : "particle_fluid_color_b");
                        // the pressure gradient is a difference of large neighbouring values, half floats would turn it into noise
                        state.pressure[i] = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, width, height, depth, 1, RHI_Format::R32_Float, flags, i == 0 ? "particle_fluid_pressure_a" : "particle_fluid_pressure_b");
                        RHI_CommandList::ClearTexture(state.velocity[i].get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                        RHI_CommandList::ClearTexture(state.scalar[i].get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                        RHI_CommandList::ClearTexture(state.color[i].get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                        RHI_CommandList::ClearTexture(state.pressure[i].get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                    }
                    state.aux   = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, width, height, depth, 1, RHI_Format::R16G16B16A16_Float, flags, "particle_fluid_aux");
                    RHI_CommandList::ClearTexture(state.aux.get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                    state.valid = false;
                }
                // Keep an unused grid idle and paused air readable.
                if (!wanted || frozen)
                {
                    return state.valid;
                }

                // the box sits on the ground under the focus and trails a moving car, since behind it is where its smoke is,
                // it moves in whole cells so nothing in it has to be resampled when it does
                const float cell = particle_fluid_cell_size;
                const Vector3 size(width * cell, height * cell, depth * cell);
                Vector3 center = scene.focus;
                Vector3 travel(scene.focus_velocity.x, 0.0f, scene.focus_velocity.z);
                const float speed = travel.Length();
                if (speed > 1.0f)
                {
                    center -= travel / speed * min(speed * 0.22f, size.x * 0.24f);
                }
                // low enough to hold the ground across the whole footprint, a slope drops away from the focus
                const Vector3 normal(scene.ground_plane.x, scene.ground_plane.y, scene.ground_plane.z);
                const float slope = normal.y > 0.2f ? (fabsf(normal.x) + fabsf(normal.z)) / normal.y * size.x * 0.5f : 0.0f;
                const float floor_y = scene.focus.y - clamp(slope, 0.0f, 1.4f) - cell * 2.5f;
                const Vector3 origin(floorf((center.x - size.x * 0.5f) / cell) * cell, floorf(floor_y / cell) * cell, floorf((center.z - size.z * 0.5f) / cell) * cell);

                // a teleport leaves nothing in common with the previous box
                const bool history = state.valid && (origin - state.origin).LengthSquared() < size.x * size.x * 0.25f;

                for (uint32_t i = 0; i < scene.wheel_count; ++i)
                {
                    const particle_fluid::Wheel& wheel = scene.wheels[i];
                    Sb_ParticleFluidRecord& record = records[particle_fluid_wheel_offset + i];
                    record.a = Vector4(wheel.center.x, wheel.center.y, wheel.center.z, wheel.radius);
                    record.b = Vector4(wheel.axis.x, wheel.axis.y, wheel.axis.z, wheel.half_width);
                    record.c = Vector4(wheel.velocity.x, wheel.velocity.y, wheel.velocity.z, wheel.spin);
                    record.d = Vector4(wheel.outward, 0.0f, 0.0f, 0.0f);
                }
                // The particle count covers the whole frame. Preserve its
                // mass even when the solver caps the advection step.
                const float source_scale = max(1.0f, delta_time / particle_fluid_max_step);
                const uint32_t source_count = min(static_cast<uint32_t>(sources.size()), particle_fluid_source_capacity);
                unordered_map<uint64_t, Vector3> source_positions;
                for (uint32_t i = 0; i < source_count; ++i)
                {
                    const ParticleFluidSource& source = sources[i];
                    // where it fed the fluid last frame, a first sighting or a jump has no path to deposit along
                    Vector3 previous = source.position;
                    if (const auto it = state.source_positions.find(source.id); it != state.source_positions.end())
                    {
                        if ((it->second - source.position).LengthSquared() < 9.0f)
                        {
                            previous = it->second;
                        }
                    }
                    source_positions[source.id] = source.position;

                    // a kernel narrower than a cell would land in one cell or another as the emitter moves
                    const float radius = max(source.radius, cell * 1.15f);
                    Sb_ParticleFluidRecord& record = records[particle_fluid_source_offset + i];
                    record.a = Vector4(source.position.x, source.position.y, source.position.z, radius);
                    record.b = Vector4(source.velocity.x, source.velocity.y, source.velocity.z, source.density_rate * source_scale);
                    record.c = Vector4(source.heat, source.color.x, source.tread ? -18.0f : 18.0f, source.color.y);
                    record.d = Vector4(previous.x, previous.y, previous.z, source.color.z);
                }
                state.source_positions = move(source_positions);

                const uint32_t read  = state.current;
                const uint32_t write = 1 - read;
                const uint32_t groups_x = (width + 7) / 8;
                const uint32_t groups_y = (height + 7) / 8;
                const uint32_t groups_z = (depth + 3) / 4;

                auto set_fluid_constants = [&](RenderPass& pass)
                {
                    pass.Set(pass_particles_fluid::origin, origin);
                    pass.Set(pass_particles_fluid::cell_size, cell);
                    pass.Set(pass_particles_fluid::origin_previous, history ? state.origin : origin);
                    // long frames are stepped short, the air then runs a little slow rather than blowing up
                    pass.Set(pass_particles_fluid::delta_time, min(delta_time, particle_fluid_max_step));
                    pass.Set(pass_particles_fluid::ground_plane, scene.ground_plane);
                    pass.Set(pass_particles_fluid::history_valid, history);
                    pass.Set(pass_particles_fluid::body_count, scene.box_count);
                    pass.Set(pass_particles_fluid::wheel_count, scene.wheel_count);
                    pass.Set(pass_particles_fluid::source_count, source_count);
                };

                bool all_ready = true;

                {
                    RenderPass pass("particle_fluid_advect", Renderer_Shader::particle_fluid_advect_c);
                    RHI_CommandList::UpdateBuffer(state.scene.get(), 0, sizeof(Sb_ParticleFluidRecord) * particle_fluid_record_count, records.data(), false);
                    pass.Bind("particle_fluid_scene", state.scene.get());
                    pass.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth);
                    pass.Bind(Renderer_BindingsSrv::gbuffer_normal, Renderer_RenderTarget::gbuffer_normal);
                    pass.Bind(Renderer_BindingsSrv::gbuffer_material, Renderer_RenderTarget::gbuffer_material);
                    pass.Set(pass_particles_fluid::trace_scene, tlas != nullptr);
                    if (tlas)
                        pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                    pass.Set(pass_particles_fluid::fade_rate, max(0.0f, state.quiet_time - (particle_fluid_quiet_limit - 2.0f)) * 3.5f);
                    pass.Bind("tex_fluid_velocity", state.velocity[read].get());
                    pass.Bind("tex_fluid_scalar", state.scalar[read].get());
                    pass.Bind("tex_fluid_color", state.color[read].get());
                    pass.Bind("tex_fluid_velocity_uav", state.velocity[write].get());
                    pass.Bind("tex_fluid_scalar_uav", state.scalar[write].get());
                    pass.Bind("tex_fluid_color_uav", state.color[write].get());
                    set_fluid_constants(pass);
                    pass.Dispatch(groups_x, groups_y, groups_z);
                    all_ready = all_ready && pass.Ready();
                }

                {
                    RenderPass pass("particle_fluid_vorticity", Renderer_Shader::particle_fluid_vorticity_c);
                    pass.Bind("tex_fluid_velocity", state.velocity[write].get());
                    pass.Bind("tex_fluid_aux_uav", state.aux.get());
                    set_fluid_constants(pass);
                    pass.Dispatch(groups_x, groups_y, groups_z);
                    all_ready = all_ready && pass.Ready();
                }

                {
                    RenderPass pass("particle_fluid_confine", Renderer_Shader::particle_fluid_confine_c);
                    pass.Bind("tex_fluid_velocity", state.velocity[write].get());
                    pass.Bind("tex_fluid_aux", state.aux.get());
                    pass.Bind("tex_fluid_velocity_uav", state.velocity[read].get());
                    set_fluid_constants(pass);
                    pass.Dispatch(groups_x, groups_y, groups_z);
                    all_ready = all_ready && pass.Ready();
                }

                {
                    RenderPass pass("particle_fluid_divergence", Renderer_Shader::particle_fluid_divergence_c);
                    pass.Bind("tex_fluid_velocity", state.velocity[read].get());
                    pass.Bind("tex_fluid_pressure", state.pressure[0].get());
                    pass.Bind("tex_fluid_aux_uav", state.aux.get());
                    pass.Bind("tex_fluid_pressure_uav", state.pressure[1].get());
                    set_fluid_constants(pass);
                    pass.Dispatch(groups_x, groups_y, groups_z);
                    all_ready = all_ready && pass.Ready();
                }

                {
                    RenderPass pass("particle_fluid_pressure", Renderer_Shader::particle_fluid_pressure_c);
                    set_fluid_constants(pass);
                    for (uint32_t i = 0; i < particle_fluid_pressure_iterations; ++i)
                    {
                        pass.Bind("tex_fluid_aux", state.aux.get());
                        pass.Bind("tex_fluid_pressure", state.pressure[1 - (i & 1)].get());
                        pass.Bind("tex_fluid_pressure_uav", state.pressure[i & 1].get());
                        pass.Dispatch(groups_x, groups_y, groups_z);
                        all_ready = all_ready && pass.Ready();
                    }
                }

                {
                    RenderPass pass("particle_fluid_project", Renderer_Shader::particle_fluid_project_c);
                    pass.Bind("tex_fluid_velocity", state.velocity[read].get());
                    pass.Bind("tex_fluid_aux", state.aux.get());
                    pass.Bind("tex_fluid_pressure", state.pressure[0].get());
                    pass.Bind("tex_fluid_velocity_uav", state.velocity[write].get());
                    set_fluid_constants(pass);
                    pass.Dispatch(groups_x, groups_y, groups_z);
                    all_ready = all_ready && pass.Ready();
                }

                if (!all_ready)
                {
                    // one or more solver pipelines are still compiling asynchronously, do not publish unwritten targets or mark history valid
                    state.valid     = false;
                    state.cell_size = 0.0f;
                    return false;
                }

                state.current   = write;
                state.origin    = origin;
                state.cell_size = cell;
                state.valid     = true;
                return true;
            }

            // the fluid grid for a kernel that samples it, the textures have to be bound even while it is not running
            void bind_particle_fluid(RenderPass& pass, const Vector3& origin, const float cell_size)
            {
                pass.Set(pass_particles_fluid::origin, origin);
                pass.Set(pass_particles_fluid::cell_size, cell_size);
                auto& state = m_pass_state.particle_fluid;
                if (!state.velocity[0])
                {
                    // nothing has smoked yet, a single texel stands in so no kernel is left with an empty slot
                    const uint32_t flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit;
                    if (!state.idle)
                    {
                        state.idle = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, 1, 1, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "particle_fluid_idle");
                        RHI_CommandList::ClearTexture(state.idle.get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
                    }
                    pass.Bind("tex_fluid_velocity", state.idle.get());
                    pass.Bind("tex_fluid_scalar", state.idle.get());
                    pass.Bind("tex_fluid_color", state.idle.get());
                    return;
                }
                pass.Bind("tex_fluid_velocity", state.velocity[state.current].get());
                pass.Bind("tex_fluid_scalar", state.scalar[state.current].get());
                pass.Bind("tex_fluid_color", state.color[state.current].get());
            }

            struct ParticleEmitterSnapshot
            {
                bool has_live_particles        = false;
                bool billboard_visible         = false;
                ParticleRenderMode render_mode = ParticleRenderMode::Billboard;
                ParticleBlendMode blend_mode   = ParticleBlendMode::Alpha;
                RHI_Texture* texture           = nullptr;
            };

            struct ParticlePreparedFrame
            {
                bool prepared                   = false;
                bool simulated                  = false;
                bool has_work                   = false;
                bool volume_ready               = false;
                bool volume_present             = false;
                bool volume_resolved            = false;
                bool volume_subsampled          = false;
                bool replay_particles           = false;
                uint32_t emitter_count          = 0;
                uint32_t total_particles        = 0;
                float delta_time                = 0.0f;
                RHI_Texture* tex_volume_write     = nullptr;
                RHI_Texture* tex_volume_age_write = nullptr;
                RHI_AccelerationStructure* tlas_collision = nullptr;
                vector<ParticleSystem*> emitters;
                vector<ParticleEmitterSnapshot> emitter_snapshots;
                vector<uint32_t> range_counts;
                vector<uint32_t> emit_counts;
                vector<Sb_EmitterParams> emitter_params;
                vector<float> emitter_distance;
                vector<ParticleFluidSource> fluid_sources;
                Vector3 fluid_origin            = Vector3::Zero;
                float fluid_cell_size           = 0.0f;
            };
            ParticlePreparedFrame s_particle_frame;
        }
    }

    void Renderer::PrepareParticles()
    {
        s_particle_frame.prepared         = true;
        s_particle_frame.simulated        = false;
        s_particle_frame.has_work         = false;
        s_particle_frame.volume_ready     = false;
        s_particle_frame.volume_present   = false;
        s_particle_frame.volume_resolved      = false;
        s_particle_frame.replay_particles     = false;
        s_particle_frame.tex_volume_write     = nullptr;
        s_particle_frame.tex_volume_age_write = nullptr;
        s_particle_frame.emitter_count    = 0;
        s_particle_frame.total_particles  = 0;
        s_particle_frame.fluid_sources.clear();
        s_particle_frame.emitter_snapshots.clear();

        vector<ParticleSystem*>& emitters = s_particle_frame.emitters;
        emitters.clear();
        emitters.reserve(World::GetEntitiesWithParticles().size());
        for (Entity* entity : World::GetEntitiesWithParticles())
        {
            if (!entity || !entity->GetActive())
            {
                continue;
            }
            if (ParticleSystem* ps = entity->GetComponent<ParticleSystem>())
            {
                emitters.push_back(ps);
            }
        }

        if (emitters.empty())
        {
            return;
        }

        RHI_Shader* shader_emit             = GetShader(Renderer_Shader::particle_emit_c);
        RHI_Shader* shader_simulate         = GetShader(Renderer_Shader::particle_simulate_c);
        RHI_Shader* shader_render_v         = GetShader(Renderer_Shader::particle_render_v);
        RHI_Shader* shader_render_p         = GetShader(Renderer_Shader::particle_render_p);
        RHI_Shader* shader_volume_clear     = GetShader(Renderer_Shader::particle_volume_clear_c);
        RHI_Shader* shader_volume_splat     = GetShader(Renderer_Shader::particle_volume_splat_c);
        RHI_Shader* shader_volume_resolve   = GetShader(Renderer_Shader::particle_volume_resolve_c);
        RHI_Shader* shader_volume_composite = GetShader(Renderer_Shader::particle_volume_composite_c);
        if (!shader_emit || !shader_emit->IsCompiled() ||
            !shader_simulate || !shader_simulate->IsCompiled() ||
            !shader_render_v || !shader_render_v->IsCompiled() ||
            !shader_render_p || !shader_render_p->IsCompiled())
        {
            return;
        }
        bool volume_shaders_ready =
            shader_volume_clear && shader_volume_clear->IsCompiled() &&
            shader_volume_splat && shader_volume_splat->IsCompiled() &&
            shader_volume_resolve && shader_volume_resolve->IsCompiled() &&
            shader_volume_composite && shader_volume_composite->IsCompiled();

        RHI_Buffer* buf_a               = GetBuffer(Renderer_Buffer::ParticleBufferA);
        RHI_Buffer* buf_counter         = GetBuffer(Renderer_Buffer::ParticleCounter);
        RHI_Buffer* buf_emitter         = GetBuffer(Renderer_Buffer::ParticleEmitter);
        RHI_Buffer* buf_volume_density  = GetBuffer(Renderer_Buffer::ParticleVolumeDensity);
        RHI_Buffer* buf_volume_color    = GetBuffer(Renderer_Buffer::ParticleVolumeColor);
        RHI_Texture* tex_volume             = GetRenderTarget(Renderer_RenderTarget::particle_volume);
        RHI_Texture* tex_volume_history     = GetRenderTarget(Renderer_RenderTarget::particle_volume_history);
        RHI_Texture* tex_volume_age         = GetRenderTarget(Renderer_RenderTarget::particle_volume_age);
        RHI_Texture* tex_volume_age_history = GetRenderTarget(Renderer_RenderTarget::particle_volume_age_history);
        if (!buf_a || !buf_counter || !buf_emitter)
        {
            return;
        }
        volume_shaders_ready = volume_shaders_ready && buf_volume_density && buf_volume_color && tex_volume && tex_volume_history && tex_volume_age && tex_volume_age_history;

        auto environmental = [](ParticleSystem* emitter) {
            const auto mode = emitter->GetRenderMode();
            return mode >= ParticleRenderMode::Leaf && mode <= ParticleRenderMode::LeafLitter;
        };
        std::stable_partition(emitters.begin(), emitters.end(), environmental);

        uint32_t emitter_capacity = static_cast<uint32_t>(buf_emitter->GetObjectSize() / sizeof(Sb_EmitterParams));
        uint32_t emitter_count    = std::min(static_cast<uint32_t>(emitters.size()), emitter_capacity);

        uint32_t buffer_capacity = static_cast<uint32_t>(buf_a->GetObjectSize() / sizeof(Sb_Particle));
        uint32_t total_particles = 0;
        static vector<uint32_t> range_starts;
        range_starts.assign(emitter_count, 0);
        vector<uint32_t>& range_counts = s_particle_frame.range_counts;
        range_counts.assign(emitter_count, 0);
        vector<uint32_t>& emit_counts = s_particle_frame.emit_counts;
        emit_counts.assign(emitter_count, 0);
        bool volume_present = false;
        uint64_t requested_particles[2] = {};
        uint32_t nonempty_emitters[2]   = {};
        for (uint32_t i = 0; i < emitter_count; ++i)
        {
            const uint32_t group = environmental(emitters[i]) ? 0u : 1u;
            requested_particles[group] += emitters[i]->GetMaxParticles();
            nonempty_emitters[group] += emitters[i]->GetMaxParticles() > 0 ? 1u : 0u;
        }
        uint32_t budgets[2];
        budgets[0] = static_cast<uint32_t>(std::min<uint64_t>(requested_particles[0], buffer_capacity / 2u));
        budgets[1] = buffer_capacity - budgets[0];
        for (uint32_t i = 0; i < emitter_count; i++)
        {
            range_starts[i]           = total_particles;
            const uint32_t group      = environmental(emitters[i]) ? 0u : 1u;
            const uint32_t budget     = budgets[group];
            const uint32_t guaranteed = std::min(nonempty_emitters[group], budget);
            uint32_t requested        = emitters[i]->GetMaxParticles();
            uint32_t allocation       = requested;
            if (requested_particles[group] > budget && requested > 0)
            {
                allocation = budget >= nonempty_emitters[group] ? 1u + static_cast<uint32_t>(
                    static_cast<uint64_t>(requested - 1u) * (budget - guaranteed) /
                    std::max<uint64_t>(requested_particles[group] - nonempty_emitters[group], 1u)) : 0u;
            }
            range_counts[i] = std::min(allocation, buffer_capacity - total_particles);
            total_particles += range_counts[i];
            if (total_particles >= buffer_capacity)
            {
                break;
            }
        }

        if (total_particles == 0)
        {
            return;
        }

        const bool paused      = Engine::IsFlagSet(EngineMode::Paused);
        const float delta_time = paused ? 0.0f : std::clamp(Renderer::view().frame.delta_time, 0.0f, 0.1f);

        vector<Sb_EmitterParams>& emitter_params = s_particle_frame.emitter_params;
        emitter_params.assign(emitter_count, Sb_EmitterParams{});
        vector<float>& emitter_distance = s_particle_frame.emitter_distance;
        emitter_distance.assign(emitter_count, 0.0f);
        vector<ParticleEmitterSnapshot>& snapshots = s_particle_frame.emitter_snapshots;
        snapshots.assign(emitter_count, ParticleEmitterSnapshot{});
        Camera* view_camera           = Renderer::GetViewCamera();
        math::Vector3 camera_position = view_camera ? view_camera->GetEntity()->GetPosition() : math::Vector3::Zero;

        for (uint32_t i = 0; i < emitter_count; i++)
        {
            ParticleSystem* emitter = emitters[i];
            s_particle_frame.replay_particles |= paused && emitter->IsReplaySource();
            math::Vector3 position  = emitter->GetEntity()->GetPosition();
            const float emitter_step = emitter->GetSimulationStep(delta_time);
            if (!paused || emitter_step > 0.0f)
            {
                emitter->UpdateRuntime(position, emitter_step);
                emit_counts[i] = std::min(emitter->ConsumeEmissionCount(emitter_step), range_counts[i]);
            }
            emitter_distance[i] = math::Vector3::Distance(position, camera_position);

            Sb_EmitterParams& params    = emitter_params[i];
            params.position             = position;
            params.emission_rate        = emitter->GetEmissionRate();
            params.lifetime             = emitter->GetLifetime();
            params.start_speed          = emitter->GetStartSpeed();
            params.start_size           = emitter->GetStartSize();
            params.end_size             = emitter->GetEndSize();
            params.start_color          = emitter->GetStartColor();
            params.end_color            = emitter->GetEndColor();
            params.gravity_modifier     = emitter->GetGravityModifier();
            params.radius               = emitter->GetEmissionRadius();
            params.delta_time           = emitter_step;
            params.max_particles        = total_particles;
            params.range_start          = range_starts[i];
            params.range_count          = range_counts[i];
            params.emit_count           = emit_counts[i];
            params.frame                = Renderer::view().frame.frame;
            params.emitter_count        = emitter_count;
            params.blend_mode           = static_cast<uint32_t>(emitter->GetBlendMode());
            params.lighting_mode        = static_cast<uint32_t>(emitter->GetLightingMode());
            params.render_mode          = static_cast<uint32_t>(emitter->GetRenderMode());
            params.volume_density       = emitter->GetVolumeDensity();
            params.volume_anisotropy    = emitter->GetVolumeAnisotropy();
            params.volume_shadowing     = emitter->GetVolumeShadowing();
            params.emission_direction   = emitter->GetEmissionDirection();
            params.emission_cone_angle  = emitter->GetEmissionConeAngle();
            params.directional_blend    = emitter->GetDirectionalBlend();
            params.soft_depth_scale     = emitter->GetSoftDepthScale();
            params.drag                 = emitter->GetDrag();
            params.turbulence_strength  = emitter->GetTurbulenceStrength();
            params.wind_influence       = emitter->GetWindInfluence();
            params.velocity_inheritance = emitter->GetVelocityInheritance();
            params.velocity_stretch     = emitter->GetVelocityStretch();
            params.vortex_center        = emitter->GetVortexCenter();
            params.vortex_axis          = emitter->GetVortexAxis();
            params.vortex_strength      = emitter->GetVortexStrength();
            params.vortex_radius        = emitter->GetVortexRadius();
            params.thermal_strength     = emitter->GetThermalStrength();
            params.thermal_decay        = emitter->GetThermalDecay();
            params.rollup_strength      = emitter->GetRollupStrength();
            params.wake_strength        = emitter->GetWakeStrength();
            params.churn_strength       = emitter->GetChurnStrength();
            params.collision_clearance  = emitter->GetCollisionClearance();
            params.emissive_strength    = emitter->GetEmissiveStrength();
            params.flipbook_rows        = emitter->GetFlipbookRows();
            params.flipbook_columns     = emitter->GetFlipbookColumns();
            params.flipbook_fps         = emitter->GetFlipbookFps();
            params.emitter_velocity     = emitter->GetEmitterVelocity();
            params.ground_plane         = emitter->GetGroundPlane();
            if (emitter->GetRenderMode() == ParticleRenderMode::WaterJet)
            {
                params.ground_plane = math::Vector4(0.0f, 0.0f, 0.0f, emitter->GetJetWaterline());
            }
            params.rain_occluded        = emitter->GetRainOccluded() ? 1u : 0u;
            params.leaf_material        = emitter->GetLeafMaterial();
            params.leaf_instance        = emitter->GetLeafInstance();
            params.seed_visible         = emitter->GetSeedVisible() ? 1u : 0u;
            const uint64_t owner_id     = emitter->GetEntity()->GetObjectId();
            params.owner_id_low         = static_cast<uint32_t>(owner_id);
            params.owner_id_high        = static_cast<uint32_t>(owner_id >> 32u);
            static_assert(sizeof(Sb_EmitterParams) % 16 == 0);

            ParticleEmitterSnapshot& snap = snapshots[i];
            snap.has_live_particles       = emitter->HasLiveParticles();
            snap.render_mode              = emitter->GetRenderMode();
            snap.blend_mode               = emitter->GetBlendMode();
            snap.texture                  = emitter->GetTexture();
            snap.billboard_visible        = true;
            if (view_camera)
            {
                const float margin = max(20.0f, emitter->GetEmissionRadius() * 2.0f + emitter->GetEndSize() * 4.0f + emitter->GetStartSpeed() * emitter->GetLifetime());
                const Vector3 ext(margin, margin, margin);
                snap.billboard_visible = view_camera->IsInViewFrustum(math::BoundingBox(position - ext, position + ext));
            }
        }

        {
            const float volume_max_distance  = 64.0f;
            const uint32_t volumetric_budget = particle_fluid_source_capacity;

            vector<uint32_t> candidates;
            candidates.reserve(emitter_count);
            for (uint32_t i = 0; i < emitter_count; i++)
            {
                bool eligible =
                    range_counts[i] > 0 &&
                    snapshots[i].render_mode == ParticleRenderMode::Volumetric &&
                    snapshots[i].has_live_particles &&
                    emitter_distance[i] < volume_max_distance;

                // A car can leave its own plume behind or pass outside the camera while
                // still casting a smoke shadow. Cull the actual deposits on the GPU.
                if (eligible)
                {
                    candidates.push_back(i);
                }
            }

            std::sort(candidates.begin(), candidates.end(), [&emitter_distance](uint32_t a, uint32_t b)
            {
                return emitter_distance[a] < emitter_distance[b];
            });
            if (candidates.size() > volumetric_budget)
            {
                candidates.resize(volumetric_budget);
            }

            for (uint32_t i = 0; i < emitter_count; i++)
            {
                if (emitter_params[i].render_mode == static_cast<uint32_t>(ParticleRenderMode::Volumetric))
                {
                    emitter_params[i].render_mode = static_cast<uint32_t>(ParticleRenderMode::Billboard);
                }
            }

            for (uint32_t index : candidates)
            {
                emitter_params[index].render_mode = static_cast<uint32_t>(ParticleRenderMode::Volumetric);
            }

            volume_present = !candidates.empty();

            const uint32_t splat_budget = 6000;
            uint32_t live_estimate      = 0;
            for (uint32_t index : candidates)
            {
                live_estimate += emitters[index]->GetEstimatedLiveParticles();
            }
            uint32_t splat_stride = live_estimate > splat_budget ? (live_estimate + splat_budget - 1) / splat_budget : 1;
            s_particle_frame.volume_subsampled = splat_stride > 1;
            for (uint32_t index : candidates)
            {
                emitter_params[index].volume_splat_stride = splat_stride;
            }

            for (uint32_t index : candidates)
            {
                const Sb_EmitterParams& params = emitter_params[index];
                if (emit_counts[index] == 0 || delta_time <= 0.0f)
                {
                    continue;
                }
                const float alpha = max(params.start_color.a, 0.0f) * max(params.volume_density, 0.0f);
                float parcel      = alpha * 0.69f * powf(max(params.start_size, 0.0f) * 0.5f, 3.0f);
                if (params.end_size > params.start_size && params.start_size > 0.0f)
                {
                    const float size_mean = params.start_size + (params.end_size - params.start_size) * 0.6f;
                    parcel = alpha * 0.69f * 0.75f * powf(params.start_size, 0.65f) * powf(size_mean, 2.35f) * 0.125f;
                }
                const Vector3 direction(params.emission_direction.x, 0.0f, params.emission_direction.z);
                ParticleFluidSource source;
                source.id           = emitters[index]->GetEntity()->GetObjectId();
                source.position     = params.position + direction * (params.vortex_radius * 0.45f) + Vector3(0.0f, particle_fluid_cell_size * 0.6f, 0.0f);
                source.velocity     = params.emission_direction * params.start_speed + params.emitter_velocity * params.velocity_inheritance;
                source.radius       = params.radius;
                source.density_rate = static_cast<float>(emit_counts[index]) / delta_time * parcel;
                constexpr float fluid_range = particle_fluid_cell_size * renderer_particle_fluid_width * 0.8f;
                if (source.density_rate < 0.04f || !particle_fluid::scene.valid ||
                    Vector3::DistanceSquared(source.position, particle_fluid::scene.focus) > fluid_range * fluid_range)
                {
                    continue;
                }
                emitter_params[index].fluid_tracer = 1u;
                source.tread = params.vortex_radius > 0.0f && params.rollup_strength > 0.0f;
                source.heat  = max(params.thermal_strength, 0.0f);
                source.color = Vector3(clamp(params.start_color.r, 0.0f, 1.0f), clamp(params.start_color.g, 0.0f, 1.0f), clamp(params.start_color.b, 0.0f, 1.0f));
                s_particle_frame.fluid_sources.push_back(source);
            }
        }

        s_particle_frame.has_work         = true;
        s_particle_frame.volume_ready     = volume_shaders_ready;
        s_particle_frame.volume_present   = volume_present;
        s_particle_frame.emitter_count    = emitter_count;
        s_particle_frame.total_particles  = total_particles;
        s_particle_frame.delta_time       = delta_time;
    }

    void Renderer::Pass_Particles_Simulate()
    {
        if (!s_particle_frame.prepared)
        {
            PrepareParticles();
        }
        s_particle_frame.prepared  = false;
        s_particle_frame.simulated = true;
        if (!s_particle_frame.has_work)
        {
            auto& fluid = m_pass_state.particle_fluid;
            fluid.valid = false;
            fluid.cell_size = 0.0f;
            fluid.resolved_volume = nullptr;
            fluid.source_positions.clear();
            m_pass_state.particle_volume_history.Reset();
            return;
        }

        RHI_Shader* shader_emit             = GetShader(Renderer_Shader::particle_emit_c);
        RHI_Shader* shader_simulate         = GetShader(Renderer_Shader::particle_simulate_c);
        RHI_Shader* shader_volume_clear     = GetShader(Renderer_Shader::particle_volume_clear_c);
        RHI_Shader* shader_volume_splat     = GetShader(Renderer_Shader::particle_volume_splat_c);
        RHI_Shader* shader_volume_resolve   = GetShader(Renderer_Shader::particle_volume_resolve_c);
        RHI_Buffer* buf_a                   = GetBuffer(Renderer_Buffer::ParticleBufferA);
        RHI_Buffer* buf_counter             = GetBuffer(Renderer_Buffer::ParticleCounter);
        RHI_Buffer* buf_emitter             = GetBuffer(Renderer_Buffer::ParticleEmitter);
        RHI_Buffer* buf_volume_density      = GetBuffer(Renderer_Buffer::ParticleVolumeDensity);
        RHI_Buffer* buf_volume_color        = GetBuffer(Renderer_Buffer::ParticleVolumeColor);
        RHI_Texture* tex_volume             = GetRenderTarget(Renderer_RenderTarget::particle_volume);
        RHI_Texture* tex_volume_history     = GetRenderTarget(Renderer_RenderTarget::particle_volume_history);
        RHI_Texture* tex_volume_age         = GetRenderTarget(Renderer_RenderTarget::particle_volume_age);
        RHI_Texture* tex_volume_age_history = GetRenderTarget(Renderer_RenderTarget::particle_volume_age_history);
        const uint32_t emitter_count        = s_particle_frame.emitter_count;
        const uint32_t total_particles      = s_particle_frame.total_particles;
        const bool volume_shaders_ready     = s_particle_frame.volume_ready;
        bool volume_present                 = s_particle_frame.volume_present;
        const float delta_time              = s_particle_frame.delta_time;
        auto& emitter_params                = s_particle_frame.emitter_params;
        const auto& range_counts            = s_particle_frame.range_counts;
        const auto& emit_counts             = s_particle_frame.emit_counts;
        const auto& emitter_distance        = s_particle_frame.emitter_distance;
        const auto& snapshots               = s_particle_frame.emitter_snapshots;
        const auto& fluid_sources           = s_particle_frame.fluid_sources;

        RHI_AccelerationStructure* tlas_collision = nullptr;
        if (RHI_Device::Caps().ray_tracing)
        {
            if (RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure())
            {
                if (tlas->GetRhiResource())
                {
                    tlas_collision = tlas;
                }
            }
        }

        for (uint32_t i = 0; i < emitter_count; i++)
        {
            const auto mode = snapshots[i].render_mode;
            const bool allow_traced = mode == ParticleRenderMode::Leaf || mode == ParticleRenderMode::LeafLitter ||
                (emitter_params[i].rain_occluded == 0u && (mode == ParticleRenderMode::Billboard ||
                    mode == ParticleRenderMode::Volumetric || mode == ParticleRenderMode::GrassClipping || mode == ParticleRenderMode::Clod));
            emitter_params[i].collision_traced = tlas_collision && allow_traced ? 1u : 0u;
        }

        buf_emitter->ResetOffset();
        buf_emitter->Update(emitter_params.data(), sizeof(Sb_EmitterParams) * emitter_count);

        RHI_Buffer* buf_wake = GetBuffer(Renderer_Buffer::ParticleWake);
        static_assert(sizeof(particle_wake::Source) == sizeof(Sb_ParticleWake));
        buf_wake->ResetOffset();
        buf_wake->Update(particle_wake::sources.data(), sizeof(Sb_ParticleWake) * particle_wake::capacity);

        // nothing that flies about outside may end up on the seats, see common_car_cabin.hlsl
        auto& cabin = m_pass_state.particle_fluid.cabin;
        if (!cabin)
        {
            cabin = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Vector4)), static_cast<uint32_t>(sizeof(SurfaceBody) / sizeof(Vector4)), nullptr, false, "particle_cabin");
        }
        RHI_CommandList::UpdateBuffer(cabin.get(), 0, sizeof(SurfaceBody), &GetSurfaceInteraction().body, false);

        uint32_t thread_group = 256;

        bool resolve_ran                  = false;
        RHI_Texture* tex_volume_write     = nullptr;
        RHI_Texture* tex_volume_age_write = nullptr;
        bool fluid_running                = false;
        m_pass_state.particle_fluid.resolved_volume = nullptr;
        const auto& fluid                 = m_pass_state.particle_fluid;
        {
            RenderPass pass_particles("particles");

            // the air moves first, so the particles ride this frame's flow and the march reads this frame's smoke
            fluid_running           = step_particle_fluid(fluid_sources, delta_time, tlas_collision);
            // The fluid grid still holds the live car's last cloud. Keep that
            // grid frozen and render the replay's own volumetric parcels.
            if (s_particle_frame.replay_particles) fluid_running = false;
            const Vector3 fluid_org = fluid_running ? fluid.origin : Vector3::Zero;
            const float fluid_cell  = fluid_running ? fluid.cell_size : 0.0f;

            // smoke left standing in the fluid is still there to draw after the last particle is gone
            volume_present = volume_present || fluid_running;

            // Small emitters own disjoint ranges and counters. Give each a row
            // of one dispatch so their tiny bursts can run concurrently.
            constexpr float billboard_cull_distance = 85.0f;
            {
                RenderPass pass("particle_emit", shader_emit);
                pass.Set(pass_particles_fluid::origin, fluid_org);
                pass.Set(pass_particles_fluid::cell_size, fluid_cell);
                pass.Bind(Renderer_BindingsUav::particle_buffer_a, buf_a);
                pass.Bind(Renderer_BindingsUav::particle_counter,  buf_counter);
                pass.Bind(Renderer_BindingsUav::particle_emitter,  buf_emitter);
                for (uint32_t i = 0; i < emitter_count;)
                {
                    if (emit_counts[i] == 0 || range_counts[i] == 0 || emitter_distance[i] > billboard_cull_distance)
                    {
                        ++i;
                        continue;
                    }

                    const uint32_t first = i++;
                    const uint32_t groups = (emit_counts[first] + thread_group - 1) / thread_group;
                    if (groups == 1)
                    {
                        // Zero-count rows return immediately. Stop at larger
                        // bursts or distant emitters with births to suppress.
                        while (i < emitter_count && (emit_counts[i] == 0 ||
                            (emit_counts[i] <= thread_group && emitter_distance[i] <= billboard_cull_distance)))
                            ++i;
                    }
                    pass.Set(pass_particles::emitter_index, first);
                    pass.Dispatch(groups, i - first, 1);
                }
            }

            // simulate
            {
                RenderPass pass("particle_simulate", shader_simulate);
                pass.Bind(Renderer_BindingsUav::particle_buffer_a, buf_a);
                pass.Bind(Renderer_BindingsUav::particle_counter,  buf_counter);
                pass.Bind(Renderer_BindingsUav::particle_emitter,  buf_emitter);
                pass.Bind(Renderer_BindingsUav::particle_wake,     buf_wake);
                pass.Bind("particle_fluid_scene", fluid.scene.get());
                pass.Bind("grass_bodies", fluid.cabin.get());
                pass.Set(pass_particles_fluid::body_count, particle_fluid::scene.box_count);
                pass.Bind(Renderer_BindingsSrv::gbuffer_depth,     Renderer_RenderTarget::gbuffer_depth);
                pass.Bind(Renderer_BindingsSrv::gbuffer_normal,    Renderer_RenderTarget::gbuffer_normal);
                if (tlas_collision)
                {
                    pass.Bind(Renderer_BindingsSrv::tlas,          tlas_collision);
                    pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                }
                bind_particle_fluid(pass, fluid_org, fluid_cell);
                pass.Dispatch((total_particles + thread_group - 1) / thread_group, 1, 1);
            }

            if (volume_shaders_ready && volume_present)
            {
                const uint32_t voxel_count = renderer_particle_volume_width * renderer_particle_volume_height * renderer_particle_volume_depth;

                // the resolve accumulates against the previous frame's grid, so the two swap roles each frame,
                // a secondary view has no history of its own and its reprojection belongs to the primary
                const bool use_history           = m_pass_state.particle_volume_history.valid && !IsSecondaryViewActive();
                tex_volume_write                 = m_pass_state.particle_volume_history.SelectWrite(tex_volume, tex_volume_history);
                RHI_Texture* tex_volume_read     = m_pass_state.particle_volume_history.SelectRead(tex_volume, tex_volume_history);
                tex_volume_age_write             = m_pass_state.particle_volume_history.SelectWrite(tex_volume_age, tex_volume_age_history);
                RHI_Texture* tex_volume_age_read = m_pass_state.particle_volume_history.SelectRead(tex_volume_age, tex_volume_age_history);

                bool clear_ran = false;
                {
                    RenderPass pass("particle_volume_clear", shader_volume_clear);
                    pass.Bind(Renderer_BindingsUav::particle_volume_density, buf_volume_density);
                    pass.Bind(Renderer_BindingsUav::particle_volume_color,   buf_volume_color);
                    pass.Dispatch((voxel_count + thread_group - 1) / thread_group, 1, 1);
                    clear_ran = pass.Ready();
                }

                bool splat_ran = false;
                {
                    RenderPass pass("particle_volume_splat", shader_volume_splat);
                    pass.Set(pass_particles_fluid::origin, fluid_org);
                    pass.Set(pass_particles_fluid::cell_size, fluid_cell);
                    pass.Bind(Renderer_BindingsUav::particle_buffer_a,       buf_a);
                    pass.Bind(Renderer_BindingsUav::particle_emitter,        buf_emitter);
                    pass.Bind(Renderer_BindingsUav::particle_volume_density, buf_volume_density);
                    pass.Bind(Renderer_BindingsUav::particle_volume_color,   buf_volume_color);
                    pass.Dispatch((total_particles + thread_group - 1) / thread_group, 1, 1);
                    splat_ran = pass.Ready();
                }

                if (clear_ran && splat_ran)
                {
                    RenderPass pass("particle_volume_resolve", shader_volume_resolve);
                    pass.Bind(Renderer_BindingsUav::particle_volume_density, buf_volume_density);
                    pass.Bind(Renderer_BindingsUav::particle_volume_color,   buf_volume_color);
                    pass.Bind(Renderer_BindingsUav::tex3d,                   tex_volume_write);
                    pass.Bind(Renderer_BindingsSrv::tex3d,                   tex_volume_read);
                    pass.Bind("tex_volume_age_uav",                          tex_volume_age_write);
                    pass.Bind("tex_volume_age",                              tex_volume_age_read);
                    bind_particle_fluid(pass, fluid_org, fluid_cell);
                    pass.Set(pass_particles_volumetric::reset_history, !use_history);
                    pass.Set(pass_particles_volumetric::subsampled, s_particle_frame.volume_subsampled);
                    pass.Dispatch((renderer_particle_volume_width + 7) / 8, (renderer_particle_volume_height + 7) / 8, (renderer_particle_volume_depth + 3) / 4);
                    resolve_ran = pass.Ready();
                }
            }
        }

        s_particle_frame.has_work             = true;
        s_particle_frame.volume_ready         = volume_shaders_ready;
        s_particle_frame.volume_resolved      = resolve_ran;
        s_particle_frame.emitter_count        = emitter_count;
        s_particle_frame.total_particles      = total_particles;
        s_particle_frame.tex_volume_write     = tex_volume_write;
        s_particle_frame.tex_volume_age_write = tex_volume_age_write;
        s_particle_frame.tlas_collision       = tlas_collision;
        s_particle_frame.fluid_origin         = fluid_running ? fluid.origin : Vector3::Zero;
        s_particle_frame.fluid_cell_size      = fluid_running ? fluid.cell_size : 0.0f;
        m_pass_state.particle_fluid.resolved_volume = resolve_ran ? tex_volume_write : nullptr;
    }

    void Renderer::Pass_Particles_Render()
    {
        if (!s_particle_frame.simulated)
        {
            Pass_Particles_Simulate();
        }
        s_particle_frame.simulated = false;
        if (!s_particle_frame.has_work)
        {
            return;
        }

        RHI_Shader* shader_render_v         = GetShader(Renderer_Shader::particle_render_v);
        RHI_Shader* shader_render_p         = GetShader(Renderer_Shader::particle_render_p);
        RHI_Shader* shader_volume_composite = GetShader(Renderer_Shader::particle_volume_composite_c);
        RHI_Buffer* buf_a                   = GetBuffer(Renderer_Buffer::ParticleBufferA);
        RHI_Buffer* buf_emitter             = GetBuffer(Renderer_Buffer::ParticleEmitter);
        if (!shader_render_v || !shader_render_p || !buf_a || !buf_emitter)
        {
            return;
        }

        auto to_blend_mode = [](ParticleBlendMode mode)
        {
            switch (mode)
            {
                case ParticleBlendMode::Alpha:
                    return RHI_BlendMode::ParticleAlpha;
                case ParticleBlendMode::Premultiplied:
                    return RHI_BlendMode::ParticlePremultiplied;
                case ParticleBlendMode::Additive:
                default:
                    return RHI_BlendMode::ParticleAdditive;
            }
        };

        const uint32_t emitter_count                     = s_particle_frame.emitter_count;
        const auto& snapshots                            = s_particle_frame.emitter_snapshots;
        const auto& range_counts                         = s_particle_frame.range_counts;
        const auto& emitter_params                       = s_particle_frame.emitter_params;
        const auto& emitter_distance                     = s_particle_frame.emitter_distance;
        const bool volume_shaders_ready                  = s_particle_frame.volume_ready;
        RHI_AccelerationStructure* tlas_collision        = s_particle_frame.tlas_collision;
        constexpr float billboard_cull_distance          = 85.0f;

        // render, each particle becomes a camera facing quad with the emitter selected blend mode
        // sort billboard emitters to eliminate blend thrashing and ensure clean back-to-front alpha overdraw ordering
        RHI_Texture* tex_white  = GetStandardTexture(Renderer_StandardTexture::White);
        RHI_Texture* tex_render = GetRenderTarget(Renderer_RenderTarget::frame_render);
        {
            static vector<uint32_t> draw_order;
            draw_order.clear();
            draw_order.reserve(emitter_count);
            for (uint32_t i = 0; i < emitter_count; i++)
            {
                if (range_counts[i] == 0 || !snapshots[i].has_live_particles || emitter_distance[i] > billboard_cull_distance)
                {
                    continue;
                }
                if (volume_shaders_ready && emitter_params[i].render_mode == static_cast<uint32_t>(ParticleRenderMode::Volumetric))
                {
                    continue;
                }
                if (!snapshots[i].billboard_visible)
                {
                    continue;
                }
                draw_order.push_back(i);
            }

            std::sort(draw_order.begin(), draw_order.end(), [&](uint32_t a, uint32_t b)
            {
                const bool add_a = snapshots[a].blend_mode == ParticleBlendMode::Additive;
                const bool add_b = snapshots[b].blend_mode == ParticleBlendMode::Additive;
                if (add_a != add_b)
                {
                    return !add_a; // alpha/premultiplied back-to-front first, additive sparks/flames last
                }
                if (!add_a)
                {
                    return emitter_distance[a] > emitter_distance[b];
                }
                // additive is order-independent: group by texture to reduce descriptor/state switches
                if (snapshots[a].texture != snapshots[b].texture)
                {
                    return snapshots[a].texture < snapshots[b].texture;
                }
                return emitter_distance[a] < emitter_distance[b];
            });

            RHI_Shader* vapor_shader = GetShader(Renderer_Shader::particle_vapor_p);
            const auto is_vapor = [&](uint32_t i)
            {
                return !snapshots[i].texture && snapshots[i].render_mode == ParticleRenderMode::Vapor &&
                    snapshots[i].blend_mode == ParticleBlendMode::Alpha && emitter_params[i].rain_occluded == 0u &&
                    emitter_params[i].lighting_mode == static_cast<uint32_t>(ParticleLightingMode::Lit);
            };

            // Only borrow the rate image when the general VRS pass is off.
            // Unsupported devices and distant spray use full-rate shading.
            RHI_Texture* rate = nullptr;
            RHI_Shader* rate_shader = GetShader(Renderer_Shader::particle_vapor_rate_c);
            constexpr float near_vapor = 18.0f;
            const auto can_share_vapor = [&](uint32_t i)
            {
                return emitter_distance[i] < near_vapor && emitter_params[i].soft_depth_scale <= 5.0f && is_vapor(i);
            };
            if (vapor_vrs.GetValue() && RHI_Device::Caps().vrs && !cvar_variable_rate_shading.GetValueAs<bool>() &&
                !IsSecondaryViewActive() && !cvar_restir_pt.GetValueAs<bool>() && rate_shader && rate_shader->IsCompiled() &&
                any_of(draw_order.begin(), draw_order.end(), can_share_vapor))
            {
                rate = GetRenderTarget(Renderer_RenderTarget::shading_rate);
                if (rate)
                {
                    RenderPass classify("vapor_rate", rate_shader);
                    classify.Set(pass_vapor_rate::tile_width,  RHI_Device::Caps().max_shading_rate_texel_size_x);
                    classify.Set(pass_vapor_rate::tile_height, RHI_Device::Caps().max_shading_rate_texel_size_y);
                    classify.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth);
                    classify.Bind(Renderer_BindingsUav::tex_uint, rate);
                    classify.Dispatch(rate->GetWidth(), rate->GetHeight(), 1);
                    if (!classify.Ready())
                        rate = nullptr;
                }
            }

            RenderPass pass("particle_render");
            RHI_Texture* last_rate = nullptr;
            RHI_Shader* last_shader  = nullptr;
            bool state_bound                   = false;
            RHI_BlendMode last_blend           = RHI_BlendMode::Max;
            RHI_Texture* last_particle_texture = nullptr;

            for (uint32_t i : draw_order)
            {
                RHI_Texture* tex_particle  = snapshots[i].texture;
                bool has_texture           = tex_particle != nullptr;
                RHI_Texture* bound_texture = has_texture ? tex_particle : tex_white;
                RHI_BlendMode blend        = to_blend_mode(snapshots[i].blend_mode);

                // Dense spray covers the same pixels many times. Specialize the
                // existing shader without changing the alpha draw order.
                const bool vapor = is_vapor(i);
                RHI_Texture* draw_rate = rate && can_share_vapor(i) ? rate : nullptr;
                if (draw_rate != last_rate)
                {
                    pass.Vrs(draw_rate);
                    last_rate = draw_rate;
                }
                RHI_Shader* shader = vapor && vapor_shader && vapor_shader->IsCompiled() ? vapor_shader : shader_render_p;
                if (shader != last_shader)
                {
                    pass.Shaders(shader_render_v, shader);
                    last_shader = shader;
                }
                if (!state_bound)
                {
                    pass.ColorTargets(tex_render,
                        GetRenderTarget(m_pass_state.cloud_history.valid && !IsSecondaryViewActive() ? Renderer_RenderTarget::cloud_velocity : Renderer_RenderTarget::gbuffer_velocity),
                        GetRenderTarget(get_reactivity_target(m_pass_state.reactivity_history.Write())));
                    m_pass_state.cleared_reactivity = false;
                    pass.ResolutionScale(true);

                    // At native resolution the opaque depth copy is an exact
                    // match. Reject hidden spray before shading, keeping the
                    // original depth SRV for soft edges and water.
                    RHI_Texture* opaque_depth = GetRenderTarget(Renderer_RenderTarget::gbuffer_depth_opaque_output);
                    if (opaque_depth && GetResolutionScale() == 1.0f && !IsSecondaryViewActive() && !IsStereoView() &&
                        !cvar_restir_pt.GetValueAs<bool>() && opaque_depth->GetWidth() == tex_render->GetWidth() &&
                        opaque_depth->GetHeight() == tex_render->GetHeight())
                    {
                        pass.Depth(RHI_DepthMode::ReadGreaterEqual);
                        pass.DepthTarget(Renderer_RenderTarget::gbuffer_depth_opaque_output);
                    }

                    pass.Bind("grass_bodies",          m_pass_state.particle_fluid.cabin.get());
                    pass.Bind("tex_fog_extinction",    Renderer_RenderTarget::fog_extinction);
                    pass.Bind("tex_fog_air_source",    m_pass_state.fog_source);
                    pass.Bind("tex_fog_water_source",  m_pass_state.fog_water_source);
                    pass.Bind("tex_fog_scattering",    Renderer_RenderTarget::fog_integrated);
                    pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
                    pass.Bind(Renderer_BindingsUav::particle_buffer_a,     buf_a);
                    pass.Bind(Renderer_BindingsUav::particle_emitter,      buf_emitter);
                    pass.Bind(Renderer_BindingsUav::cluster_light_grid,    Renderer_Buffer::ClusterLightGrid);
                    pass.Bind(Renderer_BindingsUav::cluster_light_indices, Renderer_Buffer::ClusterLightIndices);
                    pass.Bind(Renderer_BindingsSrv::gbuffer_depth,         Renderer_RenderTarget::gbuffer_depth);
                    pass.Bind(Renderer_BindingsSrv::tex2,                  Renderer_RenderTarget::shadow_atlas);
                    pass.Bind(Renderer_BindingsSrv::tex5,                  Renderer_RenderTarget::sky_sh);
                    pass.Bind(Renderer_BindingsSrv::tex6,                  Renderer_RenderTarget::cloud_shadow);

                    if (tlas_collision)
                    {
                        pass.Bind(Renderer_BindingsSrv::tlas,          tlas_collision);
                        pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                    }
                    pass.CullMode(RHI_CullMode::None);
                    state_bound = true;
                }

                if (blend != last_blend)
                {
                    pass.Blend(blend);
                    last_blend = blend;
                }
                if (bound_texture != last_particle_texture)
                {
                    pass.Bind(Renderer_BindingsSrv::tex, bound_texture);
                    last_particle_texture = bound_texture;
                }

                pass.Set(pass_particles::emitter_index, i);
                pass.Set(pass_particles::use_texture, has_texture);
                pass.Draw(range_counts[i] * 6);
            }
        }

        if (volume_shaders_ready && s_particle_frame.volume_resolved && s_particle_frame.tex_volume_write && s_particle_frame.tex_volume_age_write && shader_volume_composite)
        {
            {
                RenderPass pass("particle_volume_composite", shader_volume_composite);
                pass.Bind("tex_fog_extinction",    Renderer_RenderTarget::fog_extinction);
                pass.Bind("tex_fog_air_source",    m_pass_state.fog_source);
                pass.Bind("tex_fog_water_source",  m_pass_state.fog_water_source);
                pass.Bind("tex_fog_scattering",    Renderer_RenderTarget::fog_integrated);
                pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
                pass.Bind(Renderer_BindingsUav::tex, tex_render);
                if (RHI_Texture* tex_reactivity = GetRenderTarget(get_reactivity_target(m_pass_state.reactivity_history.Write())))
                {
                    pass.Bind(Renderer_BindingsUav::tex2, tex_reactivity);
                    m_pass_state.cleared_reactivity = false;
                }
                pass.Bind(Renderer_BindingsSrv::tex3d,                 s_particle_frame.tex_volume_write);
                pass.Bind("tex_volume_age",                            s_particle_frame.tex_volume_age_write);
                pass.Bind("tex_volume_noise",                          Renderer_RenderTarget::cloud_noise);
                pass.Bind("particle_fluid_scene",                      m_pass_state.particle_fluid.scene.get());
                pass.Bind("grass_bodies",                              m_pass_state.particle_fluid.cabin.get());
                pass.Set(pass_particles_fluid::body_count,              particle_fluid::scene.box_count);
                pass.Bind(Renderer_BindingsSrv::tex2,                  Renderer_RenderTarget::shadow_atlas);
                pass.Bind(Renderer_BindingsSrv::tex5,                  Renderer_RenderTarget::sky_sh);
                pass.Bind(Renderer_BindingsSrv::tex6,                  Renderer_RenderTarget::cloud_shadow);
                pass.Bind(Renderer_BindingsSrv::gbuffer_depth,         Renderer_RenderTarget::gbuffer_depth);
                pass.Bind(Renderer_BindingsUav::cluster_light_grid,    Renderer_Buffer::ClusterLightGrid);
                pass.Bind(Renderer_BindingsUav::cluster_light_indices, Renderer_Buffer::ClusterLightIndices);
                if (tlas_collision)
                {
                    pass.Bind(Renderer_BindingsSrv::tlas, tlas_collision);
                }
                bind_particle_fluid(pass, s_particle_frame.fluid_origin, s_particle_frame.fluid_cell_size);
                pass.Bind(Renderer_BindingsUav::particle_volume_density, Renderer_Buffer::ParticleVolumeDensity);
                pass.Set(pass_particles_fluid::trace_scene, tlas_collision != nullptr);
                pass.Dispatch(Renderer_RenderTarget::frame_render, Renderer::GetResolutionScale());
            }

            if (!IsSecondaryViewActive())
            {
                m_pass_state.particle_volume_history.Advance();
            }
        }
        else if (!IsSecondaryViewActive())
        {
            m_pass_state.particle_volume_history.Reset();
        }
    }

    void Renderer::Pass_Particles()
    {
        Pass_Particles_Simulate();
        Pass_Particles_Render();
    }
}
