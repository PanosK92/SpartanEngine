/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <physx/task/PxCpuDispatcher.h>
#include <physx/task/PxTask.h>
#include <physx/foundation/PxFPU.h>
#include <physx/common/PxProfileZone.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace spartan
{
    // The simulation caller can execute ready PhysX tasks while waiting for its
    // results. Workers sleep between steps instead of spinning during rendering.
    class PhysicsDispatcher final : public physx::PxCpuDispatcher
    {
    public:
        explicit PhysicsDispatcher(uint32_t count)
        {
            workers.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
                workers.emplace_back([this]
                {
                    for (;;)
                    {
                        physx::PxBaseTask* task;
                        {
                            std::unique_lock lock(mutex);
                            if (tasks.empty() && !stopping)
                            {
                                ++sleepers;
                                available.wait(lock, [this] { return stopping || !tasks.empty(); });
                                --sleepers;
                            }
                            if (tasks.empty() && stopping) return;
                            task = tasks.front();
                            tasks.pop_front();
                            if (tasks.empty()) has_tasks.store(false, std::memory_order_relaxed);
                        }
                        Run(task);
                        // A solver task often publishes its continuation within a few
                        // microseconds. Avoid parking the worker between dependent jobs, waking
                        // it again costs the publishing thread a system call for each task.
                        for (uint32_t spin = 0; spin < 1024 && !has_tasks.load(std::memory_order_relaxed); ++spin)
                            _mm_pause();
                    }
                });
        }

        ~PhysicsDispatcher() override
        {
            // Scene destruction precedes dispatcher destruction; no producers remain.
            {
                std::lock_guard lock(mutex);
                stopping = true;
            }
            available.notify_all();
            for (auto& worker : workers) worker.join();
        }

        void release() { delete this; }
        uint32_t getWorkerCount() const override { return static_cast<uint32_t>(workers.size()); }

        void submitTask(physx::PxBaseTask& task) override
        {
            bool wake;
            {
                std::lock_guard lock(mutex);
                if (task.isHighPriority()) tasks.push_front(&task);
                else tasks.push_back(&task);
                if (tasks.size() == 1) has_tasks.store(true, std::memory_order_relaxed);
                wake = sleepers != 0;
            }
            if (wake) available.notify_one();
        }

        bool Assist()
        {
            // Avoid contending with the worker publishing the next task while
            // polling an empty queue. The mutex still protects all queue access.
            if (!has_tasks.load(std::memory_order_relaxed)) return false;
            physx::PxBaseTask* task;
            {
                std::lock_guard lock(mutex);
                if (tasks.empty()) return false;
                task = tasks.front();
                tasks.pop_front();
                if (tasks.empty()) has_tasks.store(false, std::memory_order_relaxed);
            }
            Run(task);
            return true;
        }

    private:
        static void Run(physx::PxBaseTask* task)
        {
            // Worker threads and the assisting main thread need the same PhysX
            // floating-point mode; restore the caller's mode after the task.
            physx::PxFPUGuard floating_point_guard;
            {
                physx::PxProfileScoped profile(PxGetProfilerCallback(), task->getName(), false, task->getContextId());
                task->run();
            }
            task->release(); // May schedule dependent tasks; never hold the queue lock here.
        }

        std::mutex mutex;
        std::condition_variable available;
        std::deque<physx::PxBaseTask*> tasks;
        std::atomic<bool> has_tasks{false};
        std::vector<std::thread> workers;
        uint32_t sleepers = 0;
        bool stopping = false;
    };
}
