/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#if (defined(__linux__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__)
#include "hardware_monitor.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sys/resource.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
//====================================

namespace spartan::hardware_monitor
{
    namespace
    {
        struct CpuSample
        {
            std::chrono::steady_clock::time_point time;
            double process_seconds = -1.0;
            long cores             = 0;
            uint64_t busy          = 0;
            uint64_t idle          = 0;
        };

        void read_system_ticks(CpuSample& sample)
        {
#ifdef __APPLE__
            host_cpu_load_info_data_t load = {};
            mach_msg_type_number_t count   = HOST_CPU_LOAD_INFO_COUNT;
            const host_t host              = mach_host_self();
            const kern_return_t result = host_statistics(
                host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &count);
            mach_port_deallocate(mach_task_self(), host);
            if (result == KERN_SUCCESS && count == HOST_CPU_LOAD_INFO_COUNT)
            {
                sample.busy = static_cast<uint64_t>(load.cpu_ticks[CPU_STATE_USER]) +
                    load.cpu_ticks[CPU_STATE_SYSTEM] + load.cpu_ticks[CPU_STATE_NICE];
                sample.idle = load.cpu_ticks[CPU_STATE_IDLE];
            }
#else
            if (FILE* file = std::fopen("/proc/stat", "r"))
            {
                // The guest counters are already included in user and nice.
                unsigned long long user, nice, kernel, idle, io_wait, irq, soft_irq, steal;
                if (std::fscanf(file, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                    &user, &nice, &kernel, &idle, &io_wait, &irq, &soft_irq, &steal) == 8)
                {
                    sample.busy = user + nice + kernel + irq + soft_irq + steal;
                    sample.idle = idle + io_wait;
                }
                std::fclose(file);
            }
#endif
        }
    }

    void SampleCpu(HardwareUsage& usage)
    {
        static thread_local CpuSample previous;
        CpuSample current;
        current.time  = std::chrono::steady_clock::now();
        current.cores = sysconf(_SC_NPROCESSORS_ONLN);
        rusage process = {};
        if (getrusage(RUSAGE_SELF, &process) == 0)
        {
            current.process_seconds = process.ru_utime.tv_sec + process.ru_stime.tv_sec +
                (process.ru_utime.tv_usec + process.ru_stime.tv_usec) * 1e-6;
        }
        read_system_ticks(current);

        // Process time accumulates across all threads. Express it as a share of machine capacity.
        usage.cpu_process = -1.0f;
        usage.cpu_system  = -1.0f;
        const double elapsed = std::chrono::duration<double>(current.time - previous.time).count();
        if (elapsed > 0.0 && current.cores > 0 && current.cores == previous.cores &&
            previous.process_seconds >= 0.0 && current.process_seconds >= previous.process_seconds)
        {
            const double fraction = (current.process_seconds - previous.process_seconds) / (elapsed * current.cores);
            usage.cpu_process = static_cast<float>(100.0 * std::min(fraction, 1.0));
        }

        if (previous.busy + previous.idle > 0 && current.busy >= previous.busy && current.idle >= previous.idle)
        {
            const uint64_t busy  = current.busy - previous.busy;
            const uint64_t total = busy + (current.idle - previous.idle);
            if (total > 0)
                usage.cpu_system = static_cast<float>(100.0 * busy / total);
        }
        previous = current;
    }
}
#endif
