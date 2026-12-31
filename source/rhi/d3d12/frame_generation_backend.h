/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#ifdef _WIN32

//= INCLUDES =====================
#include "../implementation.h"
#include "../frame_generation.h"
#include "../../math/matrix.h"
#include "../../math/vector2.h"
#include "../../math/vector3.h"
#include "../../math/rectangle.h"
#include <dxgi1_6.h>
#include <filesystem>
//================================

namespace spartan::frame_generation_d3d12
{
    struct SwapchainRequest
    {
        HWND hwnd                   = nullptr;
        DXGI_SWAP_CHAIN_DESC1* desc = nullptr;
        IDXGIFactory4* factory      = nullptr;
        ID3D12CommandQueue* queue   = nullptr;
    };

    // what a vendor needs to know about one rendered frame, both textures are in the common state and have to be left in it
    struct FrameInputs
    {
        ID3D12GraphicsCommandList* cmd_list = nullptr;
        ID3D12Resource* depth               = nullptr;
        ID3D12Resource* velocity            = nullptr;
        RHI_Format depth_format             = RHI_Format::Max;
        RHI_Format velocity_format          = RHI_Format::Max;
        uint32_t render_width               = 0;
        uint32_t render_height              = 0;
        uint32_t render_width_max           = 0;
        uint32_t render_height_max          = 0;
        uint32_t display_width              = 0;
        uint32_t display_height             = 0;
        RHI_Format display_format           = RHI_Format::Max;
        math::Vector2 jitter;               // pixels, y down, the same offset the upscalers get
        math::Vector2 velocity_to_uv;       // engine velocity to previous minus current uv
        math::Matrix view;
        math::Matrix projection;            // unjittered
        math::Matrix clip_to_previous_clip; // unjittered
        math::Vector3 position;
        math::Vector3 up;
        math::Vector3 right;
        math::Vector3 forward;
        float near_plane                    = 0.0f;
        float far_plane                     = 0.0f;
        float fov_vertical                  = 0.0f;
        float aspect_ratio                  = 0.0f;
        float delta_time_ms                 = 0.0f;
        bool reset                          = false;
    };

    // one vendor's frame generation, everything runs on the thread that owns the frame
    class Backend
    {
    public:
        virtual ~Backend() = default;

        // loads the runtime and checks the gpu, called once
        virtual bool load() = 0;

        // null falls back to a plain swapchain
        virtual IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) = 0;

        // releases the swapchain and everything built on it, the gpu is idle
        virtual void destroy_swapchain(IDXGISwapChain3* swapchain) = 0;

        // the backbuffers are about to change size or format, the gpu is idle
        virtual void before_resize() = 0;

        // start of a frame, latency reduction sleeps here
        virtual void begin_frame() {}

        virtual bool prepare(const FrameInputs& inputs) = 0;

        // null hudless presents the coming frame without a generated one
        virtual void end_frame(ID3D12Resource* hudless, RHI_Format format, const math::Rectangle& rect) = 0;

        virtual void before_present() {}
        virtual void after_present() {}

        // after the last swapchain is gone and before the device is destroyed
        virtual void shutdown() {}
    };

    Backend& get_dlss();
    Backend& get_xess();
    Backend& get_fsr();

    // the runtimes sit next to the other vendor libraries
    std::filesystem::path get_library_directory();

    // the engine stores columns contiguously, the vendors want the same row vector matrices stored by row
    void copy_row_major(const math::Matrix& matrix, float* out);
}

#endif
