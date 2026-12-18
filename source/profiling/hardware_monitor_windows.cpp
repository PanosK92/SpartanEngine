/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#ifdef _WIN32
#include "hardware_monitor.h"
#include <Windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>
#pragma comment(lib, "pdh.lib")

namespace spartan::hardware_monitor
{
    namespace
    {
        uint64_t ticks(FILETIME t)
        {
            return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        }

        struct GpuCounters
        {
            PDH_HQUERY query = nullptr;
            PDH_HCOUNTER counter = nullptr;
            std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items;
            const std::wstring process = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";

            GpuCounters()
            {
                if (PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS)
                    PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter);
            }

            ~GpuCounters()
            {
                if (query)
                    PdhCloseQuery(query);
            }

            DWORD read()
            {
                if (!counter || PdhCollectQueryData(query) != ERROR_SUCCESS)
                    return 0;

                // PDH writes the instance names behind the array. Reuse the buffer until
                // a new process or GPU context makes the current allocation too small.
                DWORD count = 0;
                DWORD bytes = static_cast<DWORD>(items.size() * sizeof(items[0]));
                auto status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, items.data());
                if (status == PDH_MORE_DATA)
                {
                    bytes = 0;
                    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_MORE_DATA)
                        return 0;
                    items.resize(bytes / sizeof(items[0]) + 64);
                    bytes = static_cast<DWORD>(items.size() * sizeof(items[0]));
                    status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, items.data());
                }
                return status == ERROR_SUCCESS ? count : 0;
            }
        };
    }

    void SampleCpu(HardwareUsage& usage)
    {
        FILETIME idle, kernel, user, creation, exit, process_kernel, process_user;
        if (!GetSystemTimes(&idle, &kernel, &user) ||
            !GetProcessTimes(GetCurrentProcess(), &creation, &exit, &process_kernel, &process_user))
            return;

        // GetSystemTimes includes idle in kernel time and only covers one processor group.
        const uint64_t total   = ticks(kernel) + ticks(user);
        const uint64_t process = ticks(process_kernel) + ticks(process_user);
        const auto now = std::chrono::steady_clock::now();
        static thread_local auto last_time = now;
        static thread_local uint64_t last_total = 0, last_idle = 0, last_process = 0;
        if (last_total && process >= last_process)
        {
            if (GetActiveProcessorGroupCount() > 1)
            {
                // A partial group total would be misleading. Normalize process time across all groups.
                const double seconds = std::chrono::duration<double>(now - last_time).count();
                const double capacity = seconds * 1e7 * GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
                if (capacity > 0)
                    usage.cpu_process = static_cast<float>(std::min(100.0, 100.0 * (process - last_process) / capacity));
            }
            else if (total > last_total && ticks(idle) >= last_idle)
            {
                const double scale = 100.0 / (total - last_total);
                usage.cpu_process = static_cast<float>(std::min(100.0, (process - last_process) * scale));
                usage.cpu_system  = static_cast<float>(std::max(0.0, 100.0 - (ticks(idle) - last_idle) * scale));
            }
        }
        last_time    = now;
        last_total   = total;
        last_process = process;
        last_idle    = ticks(idle);
    }

    void SampleGpu(HardwareUsage& usage)
    {
        static thread_local GpuCounters gpu;
        const DWORD count = gpu.read();
        // Select Spartan's busiest engine. Graphics, compute and copy can overlap,
        // so adding their percentages would overstate utilization.
        std::wstring_view engine;
        double busiest = -1.0;
        for (DWORD i = 0; i < count; ++i)
        {
            const auto& item = gpu.items[i];
            if (item.FmtValue.CStatus > PDH_CSTATUS_NEW_DATA || item.FmtValue.doubleValue <= busiest)
                continue;
            const std::wstring_view name = item.szName;
            if (name.starts_with(gpu.process))
            {
                busiest = item.FmtValue.doubleValue;
                engine = name.substr(gpu.process.size());
            }
        }
        if (engine.empty())
            return;

        // Match the entire adapter LUID, physical GPU and engine suffix, across all PIDs.
        double total = 0.0;
        for (DWORD i = 0; i < count; ++i)
        {
            const auto& item = gpu.items[i];
            if (item.FmtValue.CStatus <= PDH_CSTATUS_NEW_DATA && item.FmtValue.doubleValue > 0.0 &&
                std::wstring_view(item.szName).ends_with(engine))
                total += item.FmtValue.doubleValue;
        }
        usage.gpu_process = static_cast<float>(std::min(100.0, busiest));
        usage.gpu_system  = static_cast<float>(std::min(100.0, total));
    }
}
#endif
