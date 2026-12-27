/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include "../math/rectangle.h"
#include "definitions.h"
//==========================

namespace spartan
{
    // frame generation always comes from the vendor of the selected upscaler
    enum class RHI_FrameGeneration_Vendor : uint8_t
    {
        None,
        Dlss,
        Xess,
        Fsr
    };

    // the main swapchain becomes the vendor's swapchain while r.frame_generation is on, it presents one generated frame between every two rendered ones
    // d3d12 has dlss, xess and fsr, vulkan has fsr
    class RHI_FrameGeneration
    {
    public:
        static void Shutdown();

        // the vendor r.antialiasing_upsampling asks for, none without a vendor upscaler
        static RHI_FrameGeneration_Vendor GetSelectedVendor();
        static const char* GetVendorName(RHI_FrameGeneration_Vendor vendor);

        // the selected vendor's runtime loaded and the device can run it, the first call per vendor loads the runtime
        static bool IsSupported();

        // the main swapchain is a frame generation swapchain
        static bool IsActive();

        // the vendor behind the main swapchain, none while inactive
        static RHI_FrameGeneration_Vendor GetActiveVendor();

        // the next generated frame must not blend across a camera cut
        static void ResetHistory();
        static bool ConsumeHistoryReset();

        // records the frame inputs, depth and velocity are the render resolution targets the upscaler consumed
        static void Prepare(RHI_Texture* tex_depth, RHI_Texture* tex_velocity);

        // preserve the display-encoded scene before editor overlays and on-screen text are drawn
        static void CaptureScene(RHI_Texture* texture);
        static RHI_Texture* GetScene();

        // backbuffer copy without ui, the vendors diff it against the backbuffer to keep ui pixels out of interpolation
        static RHI_Texture* GetHudlessTarget(uint32_t width, uint32_t height, RHI_Format format);
        static void SetHudlessRecorded();

        // backbuffer area that holds the 3d view, zero size means the whole backbuffer
        static void SetGenerationRect(const math::Rectangle& rect);

        // target aspect of the cinematic letterbox drawn this frame, 0 is off, the bars are cropped out of the generation rect
        static void SetLetterbox(float aspect);

        // runs on the frame command list before it is submitted for presentation
        static void EndFrame(RHI_CommandList* cmd_list, RHI_SwapChain* swapchain);

        // runs before a swapchain recreation that can change the size or format
        static void OnSwapChainRecreate();

        // frames the vendors interpolated since startup, may be counted from a vendor present thread
        static uint64_t GetGeneratedFrameCount();
        static void OnFramesGenerated(uint32_t count);

        // shared state, implemented in frame_generation.cpp
        static RHI_Texture* ConsumeHudlessRecorded();
        static bool HasPresentationSource();
        static math::Rectangle GetGenerationRect(uint32_t backbuffer_width, uint32_t backbuffer_height);
        static void ReleaseHudless();
    };
}
