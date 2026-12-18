/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "profiling/profiler_trace.h"

struct ImGuiTextFilter;

// A grouped row jumps to its longest invocation in the selected capture.
int profiler_passes(const spartan::ProfilerTrace::Capture& capture, const spartan::ProfilerTrace::Analysis& analysis,
    const ImGuiTextFilter& filter, bool show_cpu, bool show_gpu, float height);
