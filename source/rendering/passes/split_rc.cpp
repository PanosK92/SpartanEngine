/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include "../renderer_internal.h"
#include "../../rhi/buffer.h"
#include "../../rhi/texture_streaming.h"
#include "../../core/window.h"
//=============================================

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        constexpr uint32_t probe_limit = 131072;
        constexpr uint32_t hash_slots  = 4 * probe_limit;
        constexpr uint32_t nodes       = 4 * probe_limit;
        constexpr uint32_t stride      = 32 * probe_limit;
        constexpr uint32_t bins        = 4 * stride;
        constexpr uint32_t batch_limit = 262144;
        constexpr uint32_t hit_stride  = 32; // SavedHit in split_rc_common.hlsl

        struct SplitField
        {
            uint32_t width        = 0;
            uint32_t height       = 0;
            uint32_t frame        = 0;
            uint32_t stationary   = 0;
            uint32_t phase        = 0;
            uint32_t rate         = 0;
            uint32_t multibounce  = 0;
            uint32_t shadows      = 0;
            uint32_t contact      = 0;
            uint32_t mode         = 0;
            uint64_t revision     = 0;
            uint64_t published    = 0;
            float interval        = 0;
            bool changing         = false;
            bool mips             = false;
            bool valid            = false;
            Matrix camera         = Matrix::Identity;
            Vector3 eye           = Vector3::Zero;
            Vector2 depth_jitter  = Vector2::Zero;
            unique_ptr<RHI_Texture> diffuse;
            unique_ptr<RHI_Texture> specular;
            unique_ptr<RHI_Texture> atlas;
            unique_ptr<RHI_Buffer> keys;
            unique_ptr<RHI_Buffer> indices;
            unique_ptr<RHI_Buffer> probes;
            unique_ptr<RHI_Buffer> life;
            unique_ptr<RHI_Buffer> free_list;
            unique_ptr<RHI_Buffer> rays;
            unique_ptr<RHI_Buffer> totals;
            unique_ptr<RHI_Buffer> fluence;
            unique_ptr<RHI_Buffer> counts;
            unique_ptr<RHI_Buffer> quality;
            unique_ptr<RHI_Buffer> votes;
            unique_ptr<RHI_Buffer> merged;
            unique_ptr<RHI_Buffer> receivers;
            unique_ptr<RHI_Buffer> depths;
            unique_ptr<RHI_Buffer> hits;
            unique_ptr<RHI_Buffer> heads;
            unique_ptr<RHI_Buffer> links;
            unique_ptr<RHI_Buffer> colors;
            unique_ptr<RHI_Buffer> edges;
            unique_ptr<RHI_Buffer> grid;
            unique_ptr<RHI_Buffer> args;
        };

        SplitField field;

        void allocate_field(uint32_t width, uint32_t height)
        {
            const uint32_t pixels      = width * height;
            const uint32_t grid_width  = (width + 2) / 3;
            const uint32_t grid_height = (height + 2) / 3;
            const uint32_t flags       = RHI_Texture_Srv | RHI_Texture_Uav;
            field.width                = width;
            field.height               = height;
            field.valid                = false;
            field.diffuse              = make_unique<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "split_rc_diffuse");
            field.specular.reset();
            field.receivers            = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 16, pixels, nullptr, false, "rc_receivers");
            field.depths               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, pixels, nullptr, false, "rc_depths");
            field.hits                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, hit_stride, pixels, nullptr, false, "rc_hits");
            field.edges                = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, pixels, nullptr, false, "rc_edges");
            field.grid                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 8, grid_width * grid_height, nullptr, false, "rc_grid");

            if (field.atlas)
            {
                return;
            }

            field.atlas                = make_unique<RHI_Texture>(RHI_Texture_Type::Type2D, 4096, 2048, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "split_rc_atlas");
            field.keys                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 4 * hash_slots, nullptr, false, "rc_keys");
            field.indices              = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 4 * hash_slots, nullptr, false, "rc_indices");
            field.probes               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, nodes, nullptr, false, "rc_probes");
            field.life                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, nodes, nullptr, false, "rc_life");
            field.free_list            = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, nodes, nullptr, false, "rc_free_list");
            field.rays                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 2 * nodes, nullptr, false, "rc_rays");
            field.totals               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 32, nullptr, false, "rc_totals");
            field.fluence              = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 16, bins, nullptr, false, "rc_fluence");
            field.counts               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, bins, nullptr, false, "rc_counts");
            field.quality              = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, nodes, nullptr, false, "rc_quality");
            field.votes                = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, nodes, nullptr, false, "rc_votes");
            field.merged               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 8, 7 * stride / 4, nullptr, false, "rc_merged");
            field.heads                = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, bins, nullptr, false, "rc_heads");
            field.links                = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 8, 8 * batch_limit, nullptr, false, "rc_links");
            field.colors               = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 16, batch_limit, nullptr, false, "rc_colors");
            field.args                 = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 8, nullptr, false, "rc_args");
        }

        bool field_ready()
        {
            return field.valid && field.frame == Renderer::view().frame.frame && Renderer::WantsSplitRc() &&
                !Renderer::IsStereoView() && !Renderer::IsSecondaryViewActive() && !Renderer::IsRestirActive();
        }

        uint32_t diagnostic_mode()
        {
            if (cvar_debug_view.GetValue() || cvar_meshlet_visualize.GetValue() || cvar_cluster_visualize.GetValue() || cvar_fog_debug.GetValue())
            {
                return 0;
            }
            if (cvar_ray_traced_gi_debug.GetValue() != 0.0f)
            {
                return cvar_ray_traced_gi.GetValue() == 2.0f ? 4u : 0u;
            }
            return cvar_split_rc_specular.GetValue() > 1.0f ? cvar_split_rc_specular.GetValueAs<uint32_t>() : 0u;
        }
    }

    bool Renderer::SupportsSplitRc()
    {
        const RHI_DeviceCaps& caps = RHI_Device::Caps();
        // The trace pass binds 14 storage buffers. Fluence is the largest fixed allocation.
        return caps.inline_ray_tracing && caps.wave32 && caps.max_dynamic_storage_buffers >= 14 &&
               caps.max_storage_buffer_range >= bins * sizeof(Vector4);
    }

    bool Renderer::WantsSplitRc()
    {
        return SupportsSplitRc() && cvar_split_rc_enabled.GetValue() && !cvar_restir_pt.GetValueAs<bool>() &&
            !cvar_path_tracing.GetValueAs<bool>() && (cvar_ray_traced_gi.GetValue() == 2.0f || cvar_ray_traced_reflections.GetValue() == 2.0f);
    }

    void Renderer::ReleaseSplitRc()
    {
        if (field.atlas)
        {
            field = {};
        }
    }

    void Renderer::BindSplitRc(RenderPass& pass, bool transparent)
    {
        const bool available = !transparent && field_ready();
        RHI_Texture* black   = GetStandardTexture(Renderer_StandardTexture::Black);
        pass.Set(pass_light_image_based::split_diffuse, available && cvar_ray_traced_gi.GetValue() == 2.0f);
        pass.Set(pass_light_image_based::split_specular, available && cvar_ray_traced_reflections.GetValue() == 2.0f);
        pass.Set(pass_light_image_based::split_contact, available && field.contact != 0);

        // Only one diffuse solver can supply sky visibility for environment reflections.
        RHI_Texture* diffuse = available ? field.diffuse.get() : black;
        if (!transparent && IsRayTracedGiActive() && m_pass_state.rt_gi_history.valid)
        {
            diffuse = GetRenderTarget(Renderer_RenderTarget::rt_gi_sky_visibility);
        }
        pass.Bind(Renderer_BindingsSrv::tex, diffuse);
        pass.Bind(Renderer_BindingsSrv::tex4, available && field.specular ? field.specular.get() : black);
    }

    void Renderer::Pass_SplitRcDiagnostic()
    {
        if (!field_ready() || !field.mode)
        {
            return;
        }

        RenderPass pass("split_rc_diagnostic", Renderer_Shader::split_rc_diagnostic_c);
        pass.CommonTextures();
        pass.Set(pass_split_rc::mode, field.mode);
        pass.Set(pass_split_rc::contact, field.contact);
        pass.Bind(Renderer_BindingsSrv::tex, field.diffuse.get());
        pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::lut_brdf_specular);
        pass.Bind(Renderer_BindingsSrv::tex4, field.specular ? field.specular.get() : GetStandardTexture(Renderer_StandardTexture::Black));
        RHI_Texture* target = GetRenderTarget(Renderer_RenderTarget::frame_render);
        pass.Bind(Renderer_BindingsUav::tex, target);
        pass.Dispatch(target);
    }

    void Renderer::Pass_SplitRc(uint32_t instances)
    {
        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (!instances || !tlas || !tlas->GetRhiResource() || m_pass_state.skip_rt_trace || Window::IsMinimized())
        {
            field.valid = false;
            return;
        }
        for (uint32_t i = static_cast<uint32_t>(Renderer_Shader::split_rc_reset_c); i <= static_cast<uint32_t>(Renderer_Shader::split_rc_diagnostic_c); ++i)
        {
            RHI_Shader* shader = GetShader(static_cast<Renderer_Shader>(i));
            if (!shader || !shader->IsCompiled())
            {
                field.valid = false;
                return;
            }
        }

        const Cb_Frame& frame    = view().frame;
        const uint32_t width     = GetScaledDimension(GetRenderTarget(Renderer_RenderTarget::frame_render)->GetWidth());
        const uint32_t height    = GetScaledDimension(GetRenderTarget(Renderer_RenderTarget::frame_render)->GetHeight());
        if (static_cast<uint64_t>(width) * height * hit_stride > RHI_Device::Caps().max_storage_buffer_range)
        {
            ReleaseSplitRc();
            return;
        }
        if (field.width != width || field.height != height)
        {
            allocate_field(width, height);
        }
        if (field.valid && field.frame == frame.frame)
        {
            return;
        }

        const uint32_t mode        = diagnostic_mode();
        const uint32_t rate        = cvar_split_rc_ray_rate.GetValueAs<uint32_t>();
        const uint32_t multibounce = cvar_split_rc_multibounce.GetValueAs<uint32_t>();
        const uint32_t shadows     = frame.options & frame_option::rt_shadows;
        const uint32_t contact     = cvar_split_rc_contact.GetValueAs<uint32_t>();
        const float interval       = cvar_split_rc_interval.GetValue();
        const bool mips            = cvar_split_rc_ray_mips.GetValueAs<bool>();
        const uint64_t revision    = m_pass_state.path_tracing.scene_revision;
        const uint64_t published   = RHI_TextureStreaming::GetStatistics().published_count;
        // A streamed mip replaces the same image. Wake a converged field to
        // sample it, but keep the probes and saved hits across upload batches.
        const bool streamed        = field.published != published;
        const bool changing        = field.valid && field.revision != revision;
        const Vector3 delta        = frame.camera_position - field.eye;
        const bool cut             = max({ fabsf(delta.x), fabsf(delta.y), fabsf(delta.z) }) >= 24.0f;
        // A paused field and its saved-hit feedback both contain the previous visibility.
        const bool reset           = !field.valid || cut || frame.frame != field.frame + 1 || changing != field.changing || shadows != field.shadows ||
                                     rate != field.rate || mips != field.mips || interval != field.interval || multibounce != field.multibounce;
        // The TLAS revision does not track vertex wind on GPU-scattered grass.
        // Keep following moving blades without dropping their probe history.
        const PassState::GpuScatterSlot& grass = m_pass_state.gpu_scatter[0];
        const bool grass_moving = grass.enabled && grass.args_baked && frame.delta_time > 0.0f &&
                                  (frame.wind.x != 0.0f || frame.wind.z != 0.0f);
        if (reset || changing || streamed || grass_moving || field.camera != frame.view_projection_unjittered || contact != field.contact)
        {
            field.stationary = 0;
        }
        // Fine splits the saved hits across more probes, so give them longer to settle.
        const bool update   = field.stationary < (multibounce == 3 ? 256u : 128u);
        field.frame         = frame.frame;
        field.camera        = frame.view_projection_unjittered;
        field.eye           = frame.camera_position;
        field.mode          = mode;
        field.contact       = contact;
        field.rate          = rate;
        field.mips          = mips;
        field.multibounce   = multibounce;
        field.shadows       = shadows;
        field.interval      = interval;
        field.changing      = changing;
        field.revision      = revision;
        field.published     = published;
        field.valid         = false;

        const bool previous        = !reset && multibounce != 0;
        const uint32_t active_rate = reset && rate != 3 ? 0u : rate;
        const uint32_t ray_width   = active_rate == 1 || active_rate == 2 ? (width + 1) / 2 : width;
        const uint32_t ray_height  = active_rate == 2 ? (height + 1) / 2 : height;
        const uint32_t secondary_x = multibounce == 1 ? (width + 3) / 4 : ray_width;
        const uint32_t secondary_y = multibounce == 1 ? (height + 3) / 4 : ray_height;
        const uint32_t grid_width  = (width + 2) / 3;
        const uint32_t grid_height = (height + 2) / 3;
        bool complete              = true;

        // Bind by reflected name so only resources used by this specialization enter
        // the RHI hazard tracker. Each dispatch is a distinct producer/consumer pass.
        const auto run = [&](Renderer_Shader shader, const char* name, uint32_t x, uint32_t y = 1, uint32_t cascade = 0,
                             uint32_t start = 0, uint32_t size = 0)
        {
            // A missing producer PSO invalidates the entire chain. In particular,
            // never read bin heads until both reset and trace have executed.
            if (!complete)
            {
                return;
            }
            RenderPass pass(name, shader);
            pass.Set(pass_split_rc::width, width);
            pass.Set(pass_split_rc::height, height);
            pass.Set(pass_split_rc::cascade, cascade);
            pass.Set(pass_split_rc::reset, reset);
            pass.Set(pass_split_rc::rate, active_rate);
            pass.Set(pass_split_rc::phase, field.phase);
            pass.Set(pass_split_rc::multibounce, multibounce);
            pass.Set(pass_split_rc::previous, previous);
            pass.Set(pass_split_rc::contact, contact);
            pass.Set(pass_split_rc::falloff, changing ? 0.97f : 255.0f / 256.0f);
            pass.Set(pass_split_rc::cutoff, interval * sqrtf(32.0f / (4.0f * 3.14159265f)));
            pass.Set(pass_split_rc::spread, mips ? 0.25f * sqrtf(4.0f * 3.14159265f / 2048.0f) : 0.0f);
            pass.Set(pass_split_rc::instances, instances);
            pass.Set(pass_split_rc::lights, m_count_shading_lights);
            pass.Set(pass_split_rc::batch_start, start);
            pass.Set(pass_split_rc::batch_size, size);
            pass.Set(pass_split_rc::mode, mode);
            pass.Set(pass_split_rc::depth_jitter, field.depth_jitter);
            pass.Bind("rc_keys", field.keys.get());
            pass.Bind("rc_indices", field.indices.get());
            pass.Bind("rc_probes", field.probes.get());
            pass.Bind("rc_life", field.life.get());
            pass.Bind("rc_free_list", field.free_list.get());
            pass.Bind("rc_rays", field.rays.get());
            pass.Bind("rc_totals", field.totals.get());
            pass.Bind("rc_fluence", field.fluence.get());
            pass.Bind("rc_counts", field.counts.get());
            pass.Bind("rc_quality", field.quality.get());
            pass.Bind("rc_votes", field.votes.get());
            pass.Bind("rc_merged", field.merged.get());
            pass.Bind("rc_receivers", field.receivers.get());
            pass.Bind("rc_depths", field.depths.get());
            pass.Bind("rc_hits", field.hits.get());
            pass.Bind("rc_heads", field.heads.get());
            pass.Bind("rc_links", field.links.get());
            pass.Bind("rc_colors", field.colors.get());
            pass.Bind("rc_edges", field.edges.get());
            pass.Bind("rc_grid", field.grid.get());
            pass.Bind("rc_args", field.args.get());
            if (shader == Renderer_Shader::split_rc_gather_c || shader >= Renderer_Shader::split_rc_atlas_c)
            {
                pass.CommonTextures(rhi_all_mips, false);
            }
            if (shader >= Renderer_Shader::split_rc_secondary_c && shader <= Renderer_Shader::split_rc_trace_c)
            {
                pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                pass.Bind(Renderer_BindingsSrv::tex3, GetLightingEnvironment());
            }
            if (shader == Renderer_Shader::split_rc_trace_c || shader == Renderer_Shader::split_rc_trace_secondary_c)
            {
                pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::shadow_atlas);
                pass.Bind(Renderer_BindingsSrv::tex6, Renderer_RenderTarget::cloud_shadow);
            }
            if (shader == Renderer_Shader::split_rc_merge_c)
            {
                pass.Bind(Renderer_BindingsUav::tex, field.atlas.get());
            }
            else if (shader >= Renderer_Shader::split_rc_ggx_grid_c)
            {
                pass.Bind(Renderer_BindingsSrv::tex, field.diffuse.get());
                pass.Bind(Renderer_BindingsUav::tex, field.specular.get());
            }
            else if (shader >= Renderer_Shader::split_rc_atlas_c)
            {
                pass.Bind(Renderer_BindingsSrv::tex, field.atlas.get());
                if (shader == Renderer_Shader::split_rc_contact_c || shader == Renderer_Shader::split_rc_contact_grid_c ||
                    shader == Renderer_Shader::split_rc_contact_edge_c)
                {
                    pass.Bind(Renderer_BindingsSrv::tex2, m_pass_state.subsurface_scattered ?
                        Renderer_RenderTarget::light_diffuse_scattered : Renderer_RenderTarget::light_diffuse);
                }
                pass.Bind(Renderer_BindingsUav::tex, field.diffuse.get());
            }
            if (x == 0)
            {
                pass.DispatchIndirect(field.args.get(), y);
            }
            else
            {
                pass.Dispatch(x, y);
            }
            complete &= pass.Ready();
        };

        const uint32_t gx = (width + 7) / 8;
        const uint32_t gy = (height + 7) / 8;
        const auto rebuild = [&]()
        {
            run(Renderer_Shader::split_rc_clear_c, "split_rc_clear", 4 * hash_slots / 64);
            for (uint32_t c = 0; c < 4; ++c)
            {
                run(Renderer_Shader::split_rc_rebuild_c, "split_rc_rebuild", (probe_limit >> (2 * c)) / 64, 1, c);
            }
        };

        // A ray has at most two spatial levels and four intervals per level.
        // Consume an entire batch before reusing its eight links per ray.
        const auto trace = [&](bool secondary, uint32_t pixels)
        {
            const uint32_t samples = !secondary && active_rate == 3 ? 2 : 1;
            for (uint32_t start = 0; start < pixels; start += batch_limit / samples)
            {
                const uint32_t size = min(pixels - start, batch_limit / samples);
                run(secondary ? Renderer_Shader::split_rc_trace_secondary_c : Renderer_Shader::split_rc_trace_c,
                    secondary ? "split_rc_trace_secondary" : "split_rc_trace", (size + 63) / 64, 1, 0, start, size);
                run(Renderer_Shader::split_rc_reduce_c, "split_rc_reduce", (size * samples * 8 + 63) / 64, 1, 0, 0, size * samples);
            }
        };

        if (update)
        {
            field.depth_jitter = frame.taa_jitter_current;
            field.phase        = reset ? 0 : (field.phase + 1) & 15;
            ++field.stationary;
            // Reset and merge exceed 65,535 groups in one dimension. Each row spans probe_limit threads.
            run(Renderer_Shader::split_rc_reset_c, "split_rc_begin", probe_limit / 64, (reset ? bins : 2 * nodes) / probe_limit);
            if (reset)
            {
                rebuild();
            }
            run(Renderer_Shader::split_rc_gather_c, "split_rc_gather", gx, gy);
            if (previous)
            {
                run(Renderer_Shader::split_rc_secondary_c, "split_rc_secondary", (secondary_x + 7) / 8, (secondary_y + 7) / 8);
            }
            for (uint32_t c = 1; c < 4; ++c)
            {
                run(Renderer_Shader::split_rc_fill_c, "split_rc_fill", (probe_limit >> (2 * (c - 1))) / 64, 1, c);
            }
            run(Renderer_Shader::split_rc_mark_c, "split_rc_mark", gx, gy);
            for (uint32_t c = 1; c < 4; ++c)
            {
                run(Renderer_Shader::split_rc_parent_c, "split_rc_parent", (probe_limit >> (2 * (c - 1))) / 64, 1, c);
            }
            rebuild();
            run(Renderer_Shader::split_rc_count_c, "split_rc_count", (ray_width + 7) / 8, (ray_height + 7) / 8);
            for (uint32_t c = 1; c < 4; ++c)
            {
                run(Renderer_Shader::split_rc_sum_c, "split_rc_sum", (probe_limit >> (2 * (c - 1))) / 64, 1, c);
            }
            for (int c = 3; c >= 0; --c)
            {
                run(Renderer_Shader::split_rc_offsets_c, "split_rc_offsets", (probe_limit >> (2 * min(c + 1, 3))) / 64, 1, c);
            }
            if (previous)
            {
                trace(true, secondary_x * secondary_y);
            }
            trace(false, ray_width * ray_height);
            for (int c = 3; c >= 0; --c)
            {
                run(Renderer_Shader::split_rc_merge_c, "split_rc_merge", probe_limit / 32, stride / probe_limit, c);
            }

            if (contact == 0)
            {
                run(Renderer_Shader::split_rc_atlas_c, "split_rc_atlas", (width + 3) / 4, height);
            }
            else if (contact == 2)
            {
                run(Renderer_Shader::split_rc_contact_c, "split_rc_contact", width, height);
            }
            else
            {
                run(Renderer_Shader::split_rc_contact_grid_c, "split_rc_contact_grid", grid_width, grid_height);
                run(Renderer_Shader::split_rc_contact_resolve_c, "split_rc_contact_resolve", gx, gy);
                run(Renderer_Shader::split_rc_contact_edge_c, "split_rc_contact_edge", 0, 0);
            }
        }

        // Reuse converged diffuse lighting and shade reflections for the current view.
        if (cvar_ray_traced_reflections.GetValue() == 2.0f)
        {
            if (!field.specular)
            {
                field.specular = make_unique<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1,
                    RHI_Format::R16G16B16A16_Float, RHI_Texture_Srv | RHI_Texture_Uav, "split_rc_specular");
            }
            if (mode == 3)
            {
                run(Renderer_Shader::split_rc_preview_c, "split_rc_preview", (width + 3) / 4, height);
            }
            else
            {
                // Keep contact visibility and near-field reads out of the GGX loop when C(-1) is off.
                const auto grid = contact ? Renderer_Shader::split_rc_ggx_grid_c : Renderer_Shader::split_rc_ggx_grid_no_contact_c;
                const auto edge = contact ? Renderer_Shader::split_rc_ggx_edge_c : Renderer_Shader::split_rc_ggx_edge_no_contact_c;
                run(grid, "split_rc_ggx_grid", (grid_width + 3) / 4, grid_height);
                run(Renderer_Shader::split_rc_ggx_resolve_c, "split_rc_ggx_resolve", gx, gy);
                run(edge, "split_rc_ggx_edge", 0, 16);
            }
        }
        else
        {
            field.specular.reset();
        }
        field.valid = complete;
    }
}
