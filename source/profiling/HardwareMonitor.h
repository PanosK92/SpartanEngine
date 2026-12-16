/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

namespace spartan
{
    // Percent of machine CPU capacity and of the same GPU engine across processes.
    // A negative value means unavailable, including the first sampling interval.
    struct HardwareUsage
    {
        float cpu_process = -1.0f;
        float cpu_system  = -1.0f;
        float gpu_process = -1.0f;
        float gpu_system  = -1.0f;
    };

    namespace hardware_monitor
    {
        void SetEnabled(bool enabled);
        HardwareUsage GetUsage();
        void Shutdown();
    }
}
