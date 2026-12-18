/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==========
#include <functional>
#include <thread>
//=====================

namespace spartan
{
    class RenderThread
    {
    public:
        static void Initialize();
        static void Shutdown();

        // submits one frame's render work to execute asynchronously on the dedicated render thread
        static void Submit(std::function<void()>&& task);

        // blocks the calling thread until any in-flight render task finishes (no-op when idle or called from render thread)
        static void WaitForIdle();

        static bool IsInitialized();
        static bool IsEnabled();
        static bool IsBusy();
        static bool IsRenderThread();
        static std::thread::id GetThreadId();

        // timing telemetry for the most recently completed render-thread frame
        static float GetLastFrameMs();
        static float GetLastWaitMs();
        static float GetLastOverlapMs();
        static void ResetFrameMetrics();
    };
}
