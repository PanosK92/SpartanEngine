/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "runtime.h"
#include "core/engine.h"
#include "core/window.h"
#include "core/timer.h"
#include "world/world_systems.h"
#include "world/world.h"
#include "rendering/renderer.h"
#include "rendering/render_thread.h"
#include "profiling/profiler.h"
#include "ui/imgui.h"

namespace spartan
{
    int RunRuntime(const std::vector<std::string>& args)
    {
        // A runtime launches an explicit world; paths are relative to the executable.
        std::string world;
        for (size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--world" && i + 1 < args.size()) world = args[++i];
            else if (FileSystem::GetExtensionFromFilePath(args[i]) == ".world") world = args[i];
        }
        if (world.empty() || !FileSystem::Exists(world)) return 1;
        Engine::Initialize(args, world);
        world_systems::Initialize();
        gui::initialize(false);
        SP_SUBSCRIBE_TO_EVENT(EventType::WorldLoaded, [](sp_variant) { Engine::SetFlag(EngineMode::Playing, true); });
        World::LoadFromFile(world);
        Timer::Reset();
        while (!Window::WantsToClose())
        {
            Profiler::FrameStart();
            Profiler::TimeBlockStart("frame_active", TimeBlockType::Cpu);
            World::ProcessPendingLoad();
            Renderer::SetPresentInRenderer(false);
            gui::begin_frame();
            if (RenderThread::IsEnabled())
            {
                Engine::TickSimulation();
                gui::prepare_render();

                RenderThread::WaitForIdle();
                Profiler::CommitRenderThreadBlocks();

                bool can_run_async = false;
                Renderer::PrepareFrame(can_run_async);
                const bool ui_snapshot_ready = can_run_async && gui::snapshot_for_render_thread();

                if (ui_snapshot_ready)
                {
                    Renderer::BeginRenderThreadHandoff();
                    Profiler::BeginRenderThreadFrame();
                    RenderThread::Submit([]()
                    {
                        Renderer::ExecuteFrame(true);
                    });
                }
                else
                {
                    Renderer::ExecuteFrame(false);
                    gui::render_prepared_sync();
                }

                Engine::FinishSimulation();
            }
            else
            {
                RenderThread::WaitForIdle();
                Profiler::CommitRenderThreadBlocks();
                Engine::Tick();
                gui::render();
            }
            Profiler::TimeBlockEnd(TimeBlockType::Cpu);
            Timer::PostTick();
            Profiler::PostTick();
        }
        gui::shutdown();
        Engine::Shutdown();
        return 0;
    }
}
