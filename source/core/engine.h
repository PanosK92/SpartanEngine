/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

namespace spartan
{
    enum class EngineMode : uint32_t
    {
        EditorVisible = 1 << 0, // off with -game, editor code stays in the binary
        Playing       = 1 << 1,
        Paused        = 1 << 2  // only valid while Playing, SetFlag/ToggleFlag enforce it
    };

    class Engine
    {
    public:
        static void Initialize(const std::vector<std::string>& args, const std::string& world_path = {});
        static void Shutdown();
        static void Tick();
        static void TickSimulation();
        static void FinishSimulation();
        static bool IsFlagSet(const EngineMode flag);
        static void SetFlag(const EngineMode flag, const bool enabled);
        static void ToggleFlag(const EngineMode flag);
        // play mode and not paused, the gate for anything that advances simulation time
        static bool IsPlayingUnpaused();
        static bool HasArgument(const std::string& argument);

        // --project-root=<directory> keeps the editor and its writable state in a separate project.
        static bool IsProjectMode();

        // --headless (or -headless, or --mcp-control --mcp-hidden): hidden window, no editor ui, no steam,
        // os mouse and gamepads ignored so only mcp injected input drives it, user settings are never written
        static bool IsHeadless();

        // --ci-smoke-test: CPU-only editor startup, idle ticks and shutdown; no window or GPU.
        static bool IsStartupSmokeTest();

        // logs how long a startup step took and how far into the process it finished
        static void LogStartupStep(const char* step);
    };
}
