/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "hardware_monitor.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <Windows.h>
#endif

namespace spartan::hardware_monitor
{
#if !defined(__EMSCRIPTEN__) && (defined(_WIN32) || defined(__linux__) || defined(__APPLE__))
    void SampleCpu(HardwareUsage& usage);
#ifdef _WIN32
    void SampleGpu(HardwareUsage& usage);
#endif

    namespace
    {
        std::thread worker;
        std::condition_variable wake;
        std::mutex control;
        bool enabled = false;
        bool stopping = false;
        HardwareUsage latest;

        void monitor()
        {
#ifdef _WIN32
            SetThreadDescription(GetCurrentThread(), L"spartan_hardware_monitor");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
            std::unique_lock lock(control);
            while (!stopping)
            {
                wake.wait(lock, [] { return enabled || stopping; });
                // Establish fresh baselines after a pause. Never hold the lock during OS calls.
                bool primed = false;
                while (enabled && !stopping)
                {
                    lock.unlock();
                    HardwareUsage sample;
                    SampleCpu(sample);
#ifdef _WIN32
                    SampleGpu(sample);
#endif
                    lock.lock();
                    if (primed && enabled)
                        latest = sample;
                    primed = true;
                    wake.wait_for(lock, std::chrono::milliseconds(500), [] { return !enabled || stopping; });
                }
            }
        }
    }

    // Only the main thread changes the state. Leave the worker asleep when unused
    // so closing the overlay never joins a query or reopens the provider on the next toggle.
    void SetEnabled(bool active)
    {
        if (enabled == active)
            return;

        if (active && !worker.joinable())
            worker = std::thread(monitor);
        {
            std::lock_guard lock(control);
            enabled = active;
            latest = {};
        }
        wake.notify_one();
    }

    HardwareUsage GetUsage()
    {
        std::unique_lock lock(control, std::try_to_lock);
        return lock ? latest : HardwareUsage{};
    }

    void Shutdown()
    {
        if (!worker.joinable())
            return;
        {
            std::lock_guard lock(control);
            stopping = true;
        }
        wake.notify_one();
        worker.join();
        stopping = enabled = false;
        latest = {};
    }
#else
    void SetEnabled(bool) {}
    HardwareUsage GetUsage() { return {}; }
    void Shutdown() {}
#endif
}
