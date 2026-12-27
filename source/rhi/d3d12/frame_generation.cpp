/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "../frame_generation.h"
#include "../implementation.h"
#include "../device.h"
#include "../command_list.h"
#include "../swap_chain.h"
#include "../texture.h"
#include "internal.h"
#include "frame_generation_backend.h"
#include "../../file_system/file_system.h"
#include "../../rendering/renderer_internal.h"
//====================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    #ifdef _WIN32
    namespace frame_generation_d3d12
    {
        namespace
        {
            struct Vendor
            {
                Backend* backend    = nullptr;
                bool load_attempted = false;
                bool available      = false;
            };

            Backend* active_backend                  = nullptr;
            RHI_FrameGeneration_Vendor active_vendor = RHI_FrameGeneration_Vendor::None;
            IDXGISwapChain3* active_swapchain        = nullptr;

            // the previous frame's camera, relative to its own position so large worlds keep their precision
            struct PreviousCamera
            {
                Matrix view_rotation;
                Matrix projection;
                Vector3 position;
                bool valid = false;
            };
            PreviousCamera previous_camera;

            Vendor& get_vendor(const RHI_FrameGeneration_Vendor vendor)
            {
                static Vendor vendors[4];
                Vendor& entry = vendors[static_cast<uint32_t>(vendor)];
                if (!entry.backend)
                {
                    switch (vendor)
                    {
                        case RHI_FrameGeneration_Vendor::Dlss: entry.backend = &get_dlss(); break;
                        case RHI_FrameGeneration_Vendor::Xess: entry.backend = &get_xess(); break;
                        case RHI_FrameGeneration_Vendor::Fsr:  entry.backend = &get_fsr();  break;
                        default: break;
                    }
                }
                return entry;
            }

            bool load(const RHI_FrameGeneration_Vendor vendor)
            {
                Vendor& entry = get_vendor(vendor);
                if (entry.backend && !entry.load_attempted && RHI_Context::device)
                {
                    entry.load_attempted = true;
                    entry.available      = entry.backend->load();
                }
                return entry.available;
            }

            Matrix get_clip_to_previous_clip(const Matrix& view, const Matrix& projection, const Vector3& position)
            {
                Matrix view_rotation = view;
                view_rotation.m30    = 0.0f;
                view_rotation.m31    = 0.0f;
                view_rotation.m32    = 0.0f;

                Matrix result = Matrix::Identity;
                if (previous_camera.valid)
                {
                    result = Matrix::Invert(projection) * Matrix::Invert(view_rotation) * Matrix::CreateTranslation(position - previous_camera.position) * previous_camera.view_rotation * previous_camera.projection;
                }

                previous_camera = { view_rotation, projection, position, true };
                return result;
            }
        }

        filesystem::path get_library_directory()
        {
            return filesystem::path(FileSystem::GetExecutableDirectory()) / "third_party";
        }

        void copy_row_major(const Matrix& matrix, float* out)
        {
            const float* columns = matrix.Data();
            for (uint32_t row = 0; row < 4; row++)
            {
                for (uint32_t column = 0; column < 4; column++)
                {
                    out[row * 4 + column] = columns[column * 4 + row];
                }
            }
        }

        // used by swap_chain.cpp
        IDXGISwapChain3* swapchain_create(HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, IDXGIFactory4* factory, ID3D12CommandQueue* queue)
        {
            const RHI_FrameGeneration_Vendor vendor = RHI_FrameGeneration::GetSelectedVendor();
            if (active_swapchain || !load(vendor))
            {
                return nullptr;
            }

            Backend* backend           = get_vendor(vendor).backend;
            IDXGISwapChain3* swapchain = backend->create_swapchain({ hwnd, desc, factory, queue });
            if (!swapchain)
            {
                return nullptr;
            }

            active_backend   = backend;
            active_vendor    = vendor;
            active_swapchain = swapchain;
            previous_camera  = {};
            RHI_FrameGeneration::ResetHistory();
            active_backend->begin_frame();
            SP_LOG_INFO("%s frame generation swapchain created", RHI_FrameGeneration::GetVendorName(vendor));
            return swapchain;
        }

        void swapchain_release(IDXGISwapChain3* swapchain)
        {
            if (!swapchain)
            {
                return;
            }

            if (swapchain != active_swapchain)
            {
                swapchain->Release();
                return;
            }

            active_backend->destroy_swapchain(swapchain);
            SP_LOG_INFO("%s frame generation swapchain destroyed", RHI_FrameGeneration::GetVendorName(active_vendor));
            active_backend   = nullptr;
            active_vendor    = RHI_FrameGeneration_Vendor::None;
            active_swapchain = nullptr;
            RHI_FrameGeneration::ReleaseHudless();
        }

        void before_present(IDXGISwapChain3* swapchain)
        {
            if (swapchain && swapchain == active_swapchain)
            {
                active_backend->before_present();
            }
        }

        void after_present(IDXGISwapChain3* swapchain)
        {
            if (swapchain && swapchain == active_swapchain)
            {
                active_backend->after_present();

                // scene inputs are recorded before the next acquire, so the next frame has to start here
                active_backend->begin_frame();
            }
        }
    }
    #endif

    void RHI_FrameGeneration::Shutdown()
    {
    #ifdef _WIN32
        using namespace frame_generation_d3d12;
        SP_ASSERT_MSG(!active_swapchain, "The swapchain has to be destroyed before frame generation shuts down");
        ReleaseHudless();
        for (const RHI_FrameGeneration_Vendor vendor : { RHI_FrameGeneration_Vendor::Dlss, RHI_FrameGeneration_Vendor::Xess, RHI_FrameGeneration_Vendor::Fsr })
        {
            Vendor& entry = get_vendor(vendor);
            if (entry.available)
            {
                entry.backend->shutdown();
                entry.available = false;
            }
        }
    #endif
    }

    bool RHI_FrameGeneration::IsSupported()
    {
    #ifdef _WIN32
        return frame_generation_d3d12::load(GetSelectedVendor());
    #else
        return false;
    #endif
    }

    bool RHI_FrameGeneration::IsActive()
    {
        return GetActiveVendor() != RHI_FrameGeneration_Vendor::None;
    }

    RHI_FrameGeneration_Vendor RHI_FrameGeneration::GetActiveVendor()
    {
    #ifdef _WIN32
        return frame_generation_d3d12::active_vendor;
    #else
        return RHI_FrameGeneration_Vendor::None;
    #endif
    }

    void RHI_FrameGeneration::OnSwapChainRecreate()
    {
    #ifdef _WIN32
        if (frame_generation_d3d12::active_backend)
        {
            frame_generation_d3d12::active_backend->before_resize();
            ResetHistory();
        }
    #endif
    }

    void RHI_FrameGeneration::Prepare(RHI_Texture* tex_depth, RHI_Texture* tex_velocity)
    {
    #ifdef _WIN32
        using namespace frame_generation_d3d12;

        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        RHI_SwapChain* swapchain  = RHI_Device::GetSwapChain();
        if (!HasPresentationSource() || !active_backend || !cmd_list || !tex_depth || !tex_velocity || !swapchain)
        {
            return;
        }

        const Cb_Frame& frame            = Renderer::view().frame;
        const Vector2& jitter            = Renderer::view().jitter_offset;
        const Vector2& resolution_render = Renderer::GetResolutionRender();
        const float resolution_scale     = Renderer::GetResolutionScale();

        FrameInputs inputs;
        inputs.depth             = static_cast<ID3D12Resource*>(tex_depth->GetRhiResource());
        inputs.velocity          = static_cast<ID3D12Resource*>(tex_velocity->GetRhiResource());
        inputs.depth_format      = tex_depth->GetFormat();
        inputs.velocity_format   = tex_velocity->GetFormat();
        inputs.render_width_max  = static_cast<uint32_t>(resolution_render.x);
        inputs.render_height_max = static_cast<uint32_t>(resolution_render.y);
        inputs.render_width      = Renderer::GetScaledDimension(inputs.render_width_max, resolution_scale);
        inputs.render_height     = Renderer::GetScaledDimension(inputs.render_height_max, resolution_scale);
        inputs.display_width     = swapchain->GetWidth();
        inputs.display_height    = swapchain->GetHeight();
        inputs.display_format    = swapchain->GetFormat();

        // the projection jitter is in ndc with y up
        inputs.jitter = Vector2(jitter.x * 0.5f * static_cast<float>(inputs.render_width), -jitter.y * 0.5f * static_cast<float>(inputs.render_height));

        // engine velocity is unjittered ndc current minus previous with y up
        inputs.velocity_to_uv = Vector2(-0.5f, 0.5f);

        inputs.view                  = frame.view;
        inputs.projection            = frame.projection * Matrix::CreateTranslation(Vector3(-jitter.x, -jitter.y, 0.0f));
        inputs.position              = frame.camera_position;
        inputs.forward               = frame.camera_forward;
        inputs.right                 = frame.camera_right;
        inputs.up                    = Vector3::Cross(inputs.forward, inputs.right);
        inputs.near_plane            = frame.camera_near;
        inputs.far_plane             = frame.camera_far;
        inputs.fov_vertical          = 2.0f * atanf(1.0f / inputs.projection.m11);
        inputs.aspect_ratio          = inputs.projection.m11 / inputs.projection.m00;
        inputs.delta_time_ms         = clamp(frame.delta_time_real * 1000.0f, 0.5f, 250.0f);
        inputs.reset                 = ConsumeHistoryReset();
        inputs.clip_to_previous_clip = get_clip_to_previous_clip(inputs.view, inputs.projection, inputs.position);

        // the vendors use legacy barriers, so both textures enter and exit in common for enhanced <-> legacy interop
        RHI_CommandList::RenderPassEnd();
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_depth);
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_velocity);
        cmd_list->FlushBarriers();

        inputs.cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        active_backend->prepare(inputs);
        cmd_list->restore_after_external_pass();
    #endif
    }

    void RHI_FrameGeneration::EndFrame(RHI_CommandList* cmd_list, RHI_SwapChain* swapchain)
    {
    #ifdef _WIN32
        using namespace frame_generation_d3d12;

        if (!swapchain || swapchain != RHI_Device::GetSwapChain())
        {
            return;
        }

        RHI_Texture* hudless = ConsumeHudlessRecorded();
        if (hudless)
        {
            d3d12_legacy_interop::PrepareCommonLayout(cmd_list, hudless);
            cmd_list->FlushBarriers();
        }

        // a frame without current scene inputs or a current ui free backbuffer is never interpolated
        if (active_backend)
        {
            ID3D12Resource* resource = hudless ? static_cast<ID3D12Resource*>(hudless->GetRhiResource()) : nullptr;
            active_backend->end_frame(resource, swapchain->GetFormat(), GetGenerationRect(swapchain->GetWidth(), swapchain->GetHeight()));
        }
    #endif
    }
}
