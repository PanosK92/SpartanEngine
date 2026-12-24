/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================================
#include "pch.h"
#include "window.h"
#include "thread_pool.h"
#include "../input/input.h"
#include "../world/world.h"
#include "../geometry/generated_cache.h"
#include "../scripting/scripting.h"
#include "../physics/physics_world.h"
#include "../profiling/profiler.h"
#include "../rendering/renderer.h"
#include "../resource/resource_cache.h"
#include "../resource/import/font_importer.h"
#include "../resource/import/model_importer.h"
#include "../resource/import/image_importer.h"
#include "../display/display.h"
#include "../memory/allocator.h"
#include "../memory/gpu_memory.h"
#include "../testing/smoke_test.h"
#include "../rhi/device.h"
#include "../xr/xr.h"
#include "../commands/console/console_commands.h"
#ifndef SP_RUNTIME
#include "../mcp/mcp_server.h"
#endif
#ifdef _WIN32
#include "../video/video.h"
#endif
#include "../steam/steam.h"
#include "../network/network.h"
#include "../resource/icon_atlas.h"
#include "settings.h"
#include "game_manifest.h"
#include <future>
#ifdef _WIN32
#include <Windows.h>
#endif
//===========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        vector<string> arguments;
        atomic<uint32_t> flags = 0;

        // milliseconds since the process was created, so time spent before main counts too
        double get_process_uptime_ms()
        {
        #ifdef _WIN32
            FILETIME creation = {}, exit = {}, kernel = {}, user = {}, now = {};
            if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
            {
                GetSystemTimePreciseAsFileTime(&now);
                const uint64_t created_100ns = (static_cast<uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
                const uint64_t now_100ns     = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
                return static_cast<double>(now_100ns - created_100ns) / 10000.0;
            }
        #endif
            static const auto first_call = chrono::steady_clock::now();
            return chrono::duration<double, milli>(chrono::steady_clock::now() - first_call).count();
        }
    }

    void Engine::LogStartupStep(const char* step)
    {
        static double last_ms = 0.0;
        const double now_ms   = get_process_uptime_ms();
        SP_LOG_INFO("Startup: %-28s %7.0f ms (at %6.0f ms)", step, now_ms - last_ms, now_ms);
        last_ms = now_ms;
    }

    void Engine::Initialize(const vector<string>& args, const string& world_path)
    {
        arguments = args;
        if (!IsProjectMode())
            GameManifest::Load();
        else if (HasArgument("-game") && !world_path.empty())
            GameManifest::LoadProject(world_path);

#ifdef SP_RUNTIME
        SetFlag(EngineMode::EditorVisible, false);
#else
        SetFlag(EngineMode::EditorVisible, !HasArgument("-game") && !GameManifest::IsPackaged());
#endif
        SetFlag(EngineMode::Playing,       true);

        // initialize
        Stopwatch timer_initialize;
        {
            Log::Initialize();
            if (IsStartupSmokeTest())
            {
                SP_LOG_INFO("Startup smoke test: initializing CPU subsystems (no window, GPU, scene or network services)");
                SetFlag(EngineMode::Playing, false);
                FontImporter::Initialize();
                ImageImporter::Initialize();
                Timer::Initialize();
                ThreadPool::Initialize();
                ResourceCache::Initialize();
                Profiler::Initialize();
                SP_LOG_INFO("Startup smoke test: core CPU subsystems ready, initializing PhysicsWorld");
                ThreadPool::AddTask([] { PhysicsWorld::Initialize(); }).get();
                SP_LOG_INFO("Startup smoke test: PhysicsWorld ready, initializing World/Scripting");
                World::Initialize();
                SP_LOG_INFO("Startup smoke test: engine initialized");
                return;
            }
            LogStartupStep("process to main");
            Settings::LoadPreInitSettings();
            FontImporter::Initialize();
            ImageImporter::Initialize();
            LogStartupStep("importers");
            Window::Initialize(args);
            LogStartupStep("window");
            Display::Initialize();
            Timer::Initialize();
            Input::Initialize();
            ThreadPool::Initialize();
            ResourceCache::Initialize();
            Profiler::Initialize();
            LogStartupStep("core systems");

            // overlap independent cpu work with the heavy renderer path
            future<void> physics_future = ThreadPool::AddTask([]()
            {
                PhysicsWorld::Initialize();
            });
            future<void> icon_decode_future = ThreadPool::AddTask([]()
            {
                IconAtlas::DecodeSources();
            });

            // Apply the start world's placement budget before even the first render targets.
            // A subsequent world load replaces it when the new root tag has been parsed.
            const string& start_world = world_path.empty() ? GameManifest::Get().start_world : world_path;
            WorldMetadata metadata;
            if (!start_world.empty()) World::ReadMetadata(start_world, metadata);
            GpuMemory::SetLocalBudget(metadata.vram_budget);

            Renderer::Initialize();
            LogStartupStep("renderer");
            Window::PumpEvents();
            World::Initialize();
            Settings::Initialize();
            SmokeTest::Initialize();
            LogStartupStep("world and settings");
#ifndef SP_RUNTIME
            if (!GameManifest::IsPackaged())
            {
                McpServer::Initialize(args);
            }
#endif
            const bool steam_wanted = !GameManifest::IsPackaged() || GameManifest::Get().steam_enabled;
            if (steam_wanted && !HasArgument("--no-steam") && !IsHeadless())
            {
                Steam::Initialize(); // must stay on the main thread, steam callbacks run here too
            }
            LogStartupStep("mcp and steam");

            physics_future.get();
            icon_decode_future.get();
            LogStartupStep("physics and icons");

            // xr is intentionally not auto initialized here, ctrl+0 brings it up on demand
            // so the openxr runtime (e.g. steamvr) is never spawned without explicit intent
        }

        // post-initialize
        {
            // gpu-capability defaults for new users (no settings file)
            // existing users keep their saved preferences
            if (!Settings::HasLoadedUserSettingsFromFile())
            {
                bool ray_tracing_supported = RHI_Device::Caps().ray_tracing;
                ConsoleRegistry::Get().SetValueFromString("r.ray_traced_reflections", std::to_string(static_cast<float>(ray_tracing_supported)));
                ConsoleRegistry::Get().SetValueFromString("r.ray_traced_sun_shadows", std::to_string(static_cast<float>(ray_tracing_supported)));
                ConsoleRegistry::Get().SetValueFromString("r.ray_traced_local_shadows", std::to_string(static_cast<float>(ray_tracing_supported)));
                ConsoleRegistry::Get().SetValueFromString("r.ray_traced_gi", std::to_string(static_cast<float>(ray_tracing_supported)));
                ConsoleRegistry::Get().SetValueFromString("r.mesh_shaders", std::to_string(static_cast<float>(RHI_Device::Caps().mesh_shaders)));

                Renderer_AntiAliasing_Upsampling aa = Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau;
                if (RHI_Device::Caps().dlss)
                {
                    aa = Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss;
                }
                else if (RHI_Device::Caps().metalfx)
                {
                    aa = Renderer_AntiAliasing_Upsampling::AA_MetalFx_Upscale_MetalFx;
                }
                ConsoleRegistry::Get().SetValueFromString("r.antialiasing_upsampling", std::to_string(static_cast<float>(aa)));
            }

            Window::PumpEvents();
            ResourceCache::LoadDefaultResources();
            Window::PumpEvents();
            LogStartupStep("default resources");
        }

        SP_LOG_INFO("%s has been initialized. Duration %.1f sec", version::c_str(), timer_initialize.GetElapsedTimeSec());
    }

    void Engine::Shutdown()
    {
        if (IsStartupSmokeTest())
        {
            SP_LOG_INFO("Startup smoke test: shutting down");
            ThreadPool::Flush();
            SP_LOG_INFO("Startup smoke test: World::Shutdown");
            World::Shutdown();
            scripting::shutdown();
            SP_LOG_INFO("Startup smoke test: ThreadPool::Shutdown");
            ThreadPool::Shutdown();
            SP_LOG_INFO("Startup smoke test: PhysicsWorld::Shutdown");
            PhysicsWorld::Shutdown();
            Profiler::Shutdown();
            Event::Shutdown();
            ImageImporter::Shutdown();
            FontImporter::Shutdown();
            SP_LOG_INFO("Startup smoke test: engine shut down");
            return;
        }
        Network::Shutdown();
        Steam::Shutdown();
#ifndef SP_RUNTIME
        McpServer::Shutdown();
#endif
#ifdef _WIN32
        Video::Shutdown();
#endif
        Profiler::Shutdown();

        // Join existing work, then keep workers available while entity Stop callbacks finish.
        ThreadPool::Flush();

        // world must tear down first, DestroyAccelerationStructures and entity
        // destructors still need live meshes and materials from the resource cache
        const string resources = World::IsLoadingFromFile() ? string() : World::GetResourceDirectory();
        World::Shutdown();
        scripting::shutdown(); // close lua while rhi is still live so script-owned resources release cleanly
        ThreadPool::Shutdown();
        ResourceCache::UnloadDefaultResources();

        PhysicsWorld::Shutdown();
        Xr::Shutdown();
        Renderer::Shutdown();
   
        Event::Shutdown();
        Window::Shutdown();
        ImageImporter::Shutdown();
        FontImporter::Shutdown();
        Settings::Shutdown();
        generated_cache::FinishSession(resources);
    }

    void Engine::TickSimulation()
    {
        if (IsStartupSmokeTest())
        {
            PhysicsWorld::Tick();
            World::Tick();
            SP_FIRE_EVENT(EventType::WorldTicked);
            PhysicsWorld::Simulate();
            return;
        }
        // pre-tick
        Input::PreTick();
#ifndef SP_RUNTIME
        McpServer::Tick();
#endif
        Steam::Tick();

        // ctrl+0 toggles openxr for whatever runtime/headset is active (steamvr, psvr2 via stvr, etc)
        if ((Input::GetKey(KeyCode::Ctrl_Left) || Input::GetKey(KeyCode::Ctrl_Right)) && Input::GetKeyDown(KeyCode::Alpha0))
        {
            if (!Xr::IsAvailable())
            {
                SP_LOG_INFO("openxr: enabling (any connected openxr headset)");
                Xr::Initialize();
            }
            else
            {
                SP_LOG_INFO("openxr: disabling");
                Xr::Shutdown();
            }
        }

        // f12 takes a screenshot, usable with the headset on
        if (Input::GetKeyDown(KeyCode::F12))
        {
            Renderer::Screenshot();
        }

#ifdef _WIN32
        // Keep the development shortcuts available in fullscreen and out of packaged games.
        if (!GameManifest::IsPackaged())
        {
            if (Input::GetKeyDownUnblocked(KeyCode::F9))
            {
                if (Video::IsRecording())
                    Video::Stop();
                else
                {
                    // Injected input follows the same privacy rule as video_recording.
                    float remaining;
                    const bool injected = Input::GetInjectedKey(KeyCode::F9, remaining);
                    Video::Start(Video::game_audio, Video::microphone && !injected, Video::desktop_audio && !injected);
                }
            }
            else if (Video::IsRecording())
            {
                if (Input::GetKeyDownUnblocked(KeyCode::F10))
                    Video::PauseRecording(!Video::IsRecordingPaused());
                if (Input::GetKeyDownUnblocked(KeyCode::F8))
                    Video::AddMarker();
            }
        }
        Video::Tick();
#endif

        // tick
        Window::Tick();
        Input::Tick();
        SP_FIRE_EVENT(EventType::InputTicked);
        Network::Tick();
        PhysicsWorld::Tick();
        World::Tick();
        SP_FIRE_EVENT(EventType::WorldTicked);
        Network::PostTick();
        PhysicsWorld::DrawDebugVisualization();
        // the physics thread steps while the frame renders, nothing after the join may see a batch in flight
        PhysicsWorld::Simulate();
        Xr::Tick();
    }

    void Engine::FinishSimulation()
    {
        PhysicsWorld::WaitForSimulation();
        Allocator::Tick();
        if (!IsStartupSmokeTest())
        {
            SmokeTest::Tick();
        }
    }

    void Engine::Tick()
    {
        TickSimulation();
        if (!IsStartupSmokeTest())
        {
            Renderer::Tick();
        }
        FinishSimulation();
    }

    bool Engine::IsFlagSet(const EngineMode flag)
    {
        return flags & static_cast<uint32_t>(flag);
    }

    void Engine::SetFlag(const EngineMode flag, const bool enabled)
    {
        if (flag == EngineMode::Paused && enabled && !IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        enabled ? (flags |= static_cast<uint32_t>(flag)) : (flags &= ~static_cast<uint32_t>(flag));

        if (flag == EngineMode::Playing && !enabled)
        {
            flags &= ~static_cast<uint32_t>(EngineMode::Paused);
        }
    }

    void Engine::ToggleFlag(const EngineMode flag)
    {
        SetFlag(flag, !IsFlagSet(flag));
    }

    bool Engine::IsPlayingUnpaused()
    {
        return IsFlagSet(EngineMode::Playing) && !IsFlagSet(EngineMode::Paused);
    }

    bool Engine::HasArgument(const string& argument)
    {
        for (const auto& arg : arguments)
        {
            if (arg == argument)
            {
                return true;
            }
        }

        return false;
    }

    bool Engine::IsProjectMode()
    {
        return any_of(arguments.begin(), arguments.end(), [](const string& arg) { return arg.starts_with("--project-root="); });
    }

    bool Engine::IsHeadless()
    {
        return IsStartupSmokeTest() || HasArgument("--headless") || HasArgument("--bake-shaders") || HasArgument("-headless") || (HasArgument("--mcp-control") && HasArgument("--mcp-hidden"));
    }

    bool Engine::IsStartupSmokeTest()
    {
        return HasArgument("--ci-smoke-test");
    }
}
