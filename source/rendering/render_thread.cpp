/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "render_thread.h"
#include "renderer.h"
#include "../profiling/profiler.h"
#if defined(_WIN32)
#include <windows.h>
#include <SDL3/SDL_init.h>
#endif
//================================

//= NAMESPACES ===============
using namespace std;
//============================

namespace spartan
{
    namespace
    {
        thread             rt_thread;
        thread::id         rt_thread_id;
        mutex              rt_mutex;
        condition_variable rt_cv_work;
        condition_variable rt_cv_done;

        function<void()>   rt_task;
        atomic<bool>       rt_initialized   = false;
        atomic<bool>       rt_ready         = false;
        atomic<bool>       rt_stopping      = false;
        atomic<bool>       rt_busy          = false;
        bool               rt_has_work      = false;

        atomic<float>      rt_last_frame_ms   = 0.0f;
        atomic<float>      rt_last_wait_ms    = 0.0f;
        atomic<float>      rt_last_overlap_ms = 0.0f;
        atomic<bool>       rt_had_async_frame = false;

        chrono::steady_clock::time_point rt_submit_time;
        chrono::steady_clock::time_point rt_finish_time;

        void set_render_thread_name()
        {
#if defined(_WIN32)
            SetThreadDescription(GetCurrentThread(), L"spartan_render_thread");
#endif
        }

        void worker_loop()
        {
            set_render_thread_name();
            rt_thread_id = this_thread::get_id();
            Profiler::SetRenderThreadId(rt_thread_id);
            rt_ready.store(true, memory_order_release);

            while (true)
            {
                function<void()> task;
                {
                    unique_lock<mutex> lock(rt_mutex);
                    rt_cv_work.wait(lock, []() { return rt_has_work || rt_stopping.load(memory_order_acquire); });

                    if (rt_stopping.load(memory_order_acquire) && !rt_has_work)
                    {
                        break;
                    }

                    task        = move(rt_task);
                    rt_has_work = false;
                }

                const auto exec_start = chrono::steady_clock::now();
                if (task)
                {
                    task();
                }
                const auto exec_end = chrono::steady_clock::now();
                const float exec_ms = static_cast<float>(chrono::duration<double, milli>(exec_end - exec_start).count());

                {
                    lock_guard<mutex> lock(rt_mutex);
                    rt_finish_time = exec_end;
                    rt_last_frame_ms.store(exec_ms, memory_order_release);
                    rt_busy.store(false, memory_order_release);
                }
                rt_cv_done.notify_all();
            }

            Profiler::SetRenderThreadId(thread::id{});
        }
    }

    void RenderThread::Initialize()
    {
        if (rt_initialized.load(memory_order_acquire))
        {
            return;
        }

        rt_stopping.store(false, memory_order_release);
        rt_busy.store(false, memory_order_release);
        rt_has_work = false;
        rt_last_frame_ms.store(0.0f, memory_order_release);
        rt_last_wait_ms.store(0.0f, memory_order_release);
        rt_last_overlap_ms.store(0.0f, memory_order_release);
        rt_had_async_frame.store(false, memory_order_release);

        rt_ready.store(false, memory_order_release);
        rt_thread = thread(worker_loop);
        // wait briefly until worker publishes its thread id so Profiler::SetRenderThreadId is ready
        while (!rt_ready.load(memory_order_acquire))
        {
            this_thread::yield();
        }
        rt_initialized.store(true, memory_order_release);
    }

    void RenderThread::Shutdown()
    {
        if (!rt_initialized.load(memory_order_acquire))
        {
            return;
        }

        WaitForIdle();

        {
            lock_guard<mutex> lock(rt_mutex);
            rt_stopping.store(true, memory_order_release);
        }
        rt_cv_work.notify_all();

        if (rt_thread.joinable())
        {
            rt_thread.join();
        }

        rt_thread_id = thread::id{};
        rt_initialized.store(false, memory_order_release);
    }

    void RenderThread::Submit(function<void()>&& task)
    {
        if (!rt_initialized.load(memory_order_acquire) || IsRenderThread())
        {
            if (task)
            {
                task();
            }
            return;
        }

        // ensure any previous frame finished before overwriting slot
        WaitForIdle();

        {
            lock_guard<mutex> lock(rt_mutex);
            rt_submit_time = chrono::steady_clock::now();
            rt_task        = move(task);
            rt_has_work    = true;
            rt_busy.store(true, memory_order_release);
            rt_had_async_frame.store(true, memory_order_release);
        }
        rt_cv_work.notify_one();
    }

    void RenderThread::WaitForIdle()
    {
        if (!rt_initialized.load(memory_order_acquire) || IsRenderThread())
        {
            return;
        }

        if (!rt_busy.load(memory_order_acquire))
        {
            if (rt_had_async_frame.exchange(false, memory_order_acq_rel))
            {
                const float frame_ms = rt_last_frame_ms.load(memory_order_acquire);
                rt_last_wait_ms.store(0.0f, memory_order_release);
                rt_last_overlap_ms.store(frame_ms, memory_order_release);
            }
            return;
        }

        const auto wait_start = chrono::steady_clock::now();
        SP_PROFILE_CPU_START("render_thread_wait");
        {
            unique_lock<mutex> lock(rt_mutex);
            auto idle = []() { return !rt_busy.load(memory_order_acquire); };
#if defined(_WIN32)
            // DXGI Present can send a synchronous message to the window owner.
            // Let Windows deliver sent messages during long joins without
            // consuming queued input or holding the render mutex in a window proc.
            if (SDL_IsMainThread())
            {
                while (!rt_cv_done.wait_for(lock, chrono::milliseconds(2), idle))
                {
                    lock.unlock();
                    MSG message;
                    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
                    lock.lock();
                }
            }
            else
#endif
            {
                rt_cv_done.wait(lock, idle);
            }
        }
        SP_PROFILE_CPU_END();
        const auto wait_end = chrono::steady_clock::now();

        if (rt_had_async_frame.exchange(false, memory_order_acq_rel))
        {
            const float wait_ms    = static_cast<float>(chrono::duration<double, milli>(wait_end - wait_start).count());
            const float frame_ms   = rt_last_frame_ms.load(memory_order_acquire);
            const float overlap_ms = max(0.0f, frame_ms - wait_ms);
            rt_last_wait_ms.store(wait_ms, memory_order_release);
            rt_last_overlap_ms.store(overlap_ms, memory_order_release);
        }
    }

    bool RenderThread::IsInitialized()
    {
        return rt_initialized.load(memory_order_acquire);
    }

    bool RenderThread::IsEnabled()
    {
        return rt_initialized.load(memory_order_acquire) && cvar_render_thread.GetValueAs<bool>();
    }

    bool RenderThread::IsBusy()
    {
        return rt_busy.load(memory_order_acquire);
    }

    bool RenderThread::IsRenderThread()
    {
        return rt_initialized.load(memory_order_acquire) && this_thread::get_id() == rt_thread_id;
    }

    thread::id RenderThread::GetThreadId()
    {
        return rt_thread_id;
    }

    float RenderThread::GetLastFrameMs()
    {
        return rt_last_frame_ms.load(memory_order_acquire);
    }

    float RenderThread::GetLastWaitMs()
    {
        return rt_last_wait_ms.load(memory_order_acquire);
    }

    float RenderThread::GetLastOverlapMs()
    {
        return rt_last_overlap_ms.load(memory_order_acquire);
    }

    void RenderThread::ResetFrameMetrics()
    {
        rt_last_frame_ms.store(0.0f, memory_order_release);
        rt_last_wait_ms.store(0.0f, memory_order_release);
        rt_last_overlap_ms.store(0.0f, memory_order_release);
    }
}
