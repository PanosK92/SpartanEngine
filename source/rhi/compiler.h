/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>
#include "../core/thread_pool.h"

namespace spartan
{
    // Dedicated queues keep driver/DXC work out of the frame's general-purpose task pool.
    // Priority tasks (shaders, live on-demand PSOs) always drain before background tasks (PSO prewarming).
    // The workers run below the normal priority, so the frame gets its cores first while they use what is left.
    class RHI_Compiler
    {
    public:
        static RHI_Compiler& Shaders() { static RHI_Compiler queue(std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 16u)); return queue; }
        static RHI_Compiler& Pipelines()
        {
#if defined(API_GRAPHICS_D3D12)
            static RHI_Compiler queue(std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 12u));
#else
            static RHI_Compiler queue(1);
#endif
            return queue;
        }

        uint32_t GetWorkerCount() const { return static_cast<uint32_t>(m_workers.size()); }

        // work submitted while the queue is busy joins the running batch, so the count only resets once it drains
        struct Progress
        {
            uint32_t completed = 0;
            uint32_t submitted = 0;
        };

        std::future<void> Submit(std::function<void()> function)
        {
            return SubmitInternal(std::move(function), false);
        }

        std::future<void> SubmitBackground(std::function<void()> function)
        {
            return SubmitInternal(std::move(function), true);
        }

        // Only teardown waits. Rendering polls the published result instead.
        void Flush()
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_idle.wait(lock, [this] { return m_pending == 0; });
        }

        bool IsIdle() const           { return m_pending.load() == 0; }
        bool IsPriorityIdle() const   { return m_pending_priority.load() == 0; }
        bool IsBackgroundIdle() const { return m_pending_background.load() == 0; }
        uint32_t GetPendingCount() const { return m_pending.load(); }

        Progress GetProgress() const
        {
            Progress progress;
            progress.submitted = m_batch_submitted.load();
            progress.completed = std::min(m_batch_completed.load(), progress.submitted);
            return progress;
        }

        Progress GetBackgroundProgress() const
        {
            Progress progress;
            progress.submitted = m_bg_batch_submitted.load();
            progress.completed = std::min(m_bg_batch_completed.load(), progress.submitted);
            return progress;
        }

        ~RHI_Compiler()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stopping = true;
            }
            m_wake.notify_all();
            for (std::thread& worker : m_workers)
            {
                worker.join();
            }
        }

    private:
        std::future<void> SubmitInternal(std::function<void()> function, bool background)
        {
            std::packaged_task<void()> task(std::move(function));
            auto result = task.get_future();
#if defined(__EMSCRIPTEN__)
            // the browser build has no threads, the work is done before the caller gets its future
            if (background)
            {
                m_bg_batch_completed = 0;
                m_bg_batch_submitted = 1;
                task();
                m_bg_batch_completed = 1;
            }
            else
            {
                m_batch_completed = 0;
                m_batch_submitted = 1;
                task();
                m_batch_completed = 1;
            }
            return result;
#endif
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (background)
                {
                    if (m_pending_background == 0)
                    {
                        m_bg_batch_completed = 0;
                        m_bg_batch_submitted = 0;
                    }
                    m_background_tasks.push_back(std::move(task));
                    ++m_bg_batch_submitted;
                    ++m_pending_background;
                }
                else
                {
                    if (m_pending_priority == 0)
                    {
                        m_batch_completed = 0;
                        m_batch_submitted = 0;
                    }
                    m_tasks.push_back(std::move(task));
                    ++m_batch_submitted;
                    ++m_pending_priority;
                }
                ++m_pending;
            }
            m_wake.notify_one();
            return result;
        }

        explicit RHI_Compiler(uint32_t worker_count)
        {
#if defined(__EMSCRIPTEN__)
            worker_count = 0;
#endif
            for (uint32_t i = 0; i < worker_count; i++)
            {
                m_workers.emplace_back([this]()
                {
                    ThreadPool::LowerThreadPriority();
                    for (;;)
                    {
                        std::packaged_task<void()> task;
                        bool is_background = false;
                        {
                            std::unique_lock<std::mutex> lock(m_mutex);
                            m_wake.wait(lock, [this] { return m_stopping || !m_tasks.empty() || !m_background_tasks.empty(); });
                            if (m_tasks.empty() && m_background_tasks.empty() && m_stopping)
                                return;

                            if (!m_tasks.empty())
                            {
                                task = std::move(m_tasks.front());
                                m_tasks.pop_front();
                                is_background = false;
                            }
                            else
                            {
                                task = std::move(m_background_tasks.front());
                                m_background_tasks.pop_front();
                                is_background = true;
                            }
                        }
                        task();
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            if (is_background)
                            {
                                ++m_bg_batch_completed;
                                --m_pending_background;
                            }
                            else
                            {
                                ++m_batch_completed;
                                --m_pending_priority;
                            }
                            --m_pending;
                        }
                        m_idle.notify_all();
                    }
                });
            }
        }

        std::atomic<uint32_t> m_pending            = 0;
        std::atomic<uint32_t> m_pending_priority   = 0;
        std::atomic<uint32_t> m_pending_background = 0;
        std::atomic<uint32_t> m_batch_completed    = 0;
        std::atomic<uint32_t> m_batch_submitted    = 0;
        std::atomic<uint32_t> m_bg_batch_completed = 0;
        std::atomic<uint32_t> m_bg_batch_submitted = 0;
        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::condition_variable m_idle;
        std::deque<std::packaged_task<void()>> m_tasks;
        std::deque<std::packaged_task<void()>> m_background_tasks;
        bool m_stopping = false;
        std::vector<std::thread> m_workers;
    };
}
