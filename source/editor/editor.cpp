/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "pch.h"
#include "selection.h"
#include "world/world_systems.h"
#include "mcp/mcp_commands_car.h"
#include "world/camera_controller.h"
#include "editor.h"
#include "editor_imgui.h"
#include "editor_layout.h"
#include "general_windows.h"
#include "world_previews.h"
#include "asset_thumbnails.h"
#include "game_build.h"
#include "widgets/menu_bar.h"
#include "widgets/mesh_doctor_widget.h"
#include "widgets/project_health_widget.h"
#include "widgets/texture_viewer.h"
#include "widgets/video_recorder.h"
#include "core/engine.h"
#include "core/game_manifest.h"
#include "core/stopwatch.h"
#include "core/timer.h"
#include "core/window.h"
#include "input/input.h"
#include "profiling/profiler.h"
#include "rendering/render_thread.h"
#include "mcp/editor_mcp_commands.h"
#include "mcp/mcp_commands_diagnostics.h"
#include "mcp/mcp_commands_components.h"
#include "world/world.h"
#include "rendering/renderer.h"
#include "rhi/device.h"
#include "rhi/compiler.h"
#include "imgui/source/imgui_internal.h"
SP_WARNINGS_OFF
#include <SDL3/SDL_messagebox.h>
SP_WARNINGS_ON
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
//===============================

//= NAMESPACES =====
using namespace std;
//==================

namespace
{
    // a [Panel][Title] section in editor.ini per docked panel, imgui keeps the dock placement but not whether it was open
    void* panel_settings_read_open(ImGuiContext*, ImGuiSettingsHandler* handler, const char* name)
    {
        Widget* match = nullptr;
        static_cast<Editor*>(handler->UserData)->ForEachWidget([&](Widget* widget)
        {
            if (!match && widget->PersistsVisibility() && strcmp(widget->GetTitle(), name) == 0)
            {
                match = widget;
            }
        });
        return match;
    }

    void panel_settings_read_line(ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line)
    {
        constexpr const char* key = "Visible=";
        if (strncmp(line, key, strlen(key)) == 0)
        {
            static_cast<Widget*>(entry)->RestoreVisibility(atoi(line + strlen(key)) != 0);
        }
    }

    void panel_settings_write_all(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buffer)
    {
        static_cast<Editor*>(handler->UserData)->ForEachWidget([&](Widget* widget)
        {
            if (widget->PersistsVisibility())
            {
                buffer->appendf("[%s][%s]\nVisible=%d\n\n", handler->TypeName, widget->GetTitle(), widget->GetVisible() ? 1 : 0);
            }
        });
    }

    // must run before the first frame, that is when imgui reads editor.ini
    void register_panel_settings(Editor* editor)
    {
        ImGuiSettingsHandler handler;
        handler.TypeName   = "Panel";
        handler.TypeHash   = ImHashStr("Panel");
        handler.ReadOpenFn = panel_settings_read_open;
        handler.ReadLineFn = panel_settings_read_line;
        handler.WriteAllFn = panel_settings_write_all;
        handler.UserData   = editor;
        ImGui::AddSettingsHandler(&handler);
    }

    void on_packaged_window_resized(spartan::sp_variant)
    {
        if (spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible))
            return;

        const uint32_t width  = spartan::Window::GetWidthInPixels();
        const uint32_t height = spartan::Window::GetHeightInPixels();
        if (!spartan::RHI_Device::IsValidResolution(width, height))
            return;

        spartan::Renderer::SetViewport(static_cast<float>(width), static_cast<float>(height));
        spartan::Renderer::SetResolutionOutput(width, height);
        #if defined(__EMSCRIPTEN__)
        const float pixel_budget = static_cast<float>(1920 * 1080);
        const float scale_cap    = min(1.0f, sqrt(pixel_budget / static_cast<float>(max(width * height, 1u))));
        const uint32_t render_w  = max(static_cast<uint32_t>(static_cast<float>(width) * scale_cap) & ~1u, 64u);
        const uint32_t render_h  = max(static_cast<uint32_t>(static_cast<float>(height) * scale_cap) & ~1u, 64u);
        spartan::Renderer::SetResolutionRender(render_w, render_h);
        #endif
    }

    // a shipped game never shows the editor, it boots its start world and stays in play mode
    void start_packaged_game()
    {
        ImGui::GetIO().IniFilename = nullptr;

        // world loads clear play mode, every load (including ones a game script triggers) resumes it
        SP_SUBSCRIBE_TO_EVENT(spartan::EventType::WorldLoaded, [](spartan::sp_variant)
        {
            spartan::Engine::SetFlag(spartan::EngineMode::Playing, true);
        });

        // without the editor viewport widget, the packaged game tracks the window directly
        SP_SUBSCRIBE_TO_EVENT(spartan::EventType::WindowResized, on_packaged_window_resized);

        const spartan::GameManifestData& game = spartan::GameManifest::Get();
        if (!spartan::FileSystem::Exists(game.start_world) || !spartan::World::LoadFromFile(game.start_world))
        {
            const string message = "The start world could not be loaded:\n" + game.start_world + "\n\nThe game files may be incomplete, try verifying or reinstalling the game.";
            SP_LOG_ERROR("%s", message.c_str());
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, game.name.c_str(), message.c_str(), nullptr);
            spartan::Window::Close();
        }
    }
}

Editor::Editor(const vector<string>& args)
{
    // Resolve the same startup world for early resource placement and scene loading.
    string world_path;
    for (size_t i = 0; i + 1 < args.size(); ++i)
    {
        if (args[i] == "--world")
        {
            world_path = args[i + 1];
            break;
        }
    }
    spartan::Engine::Initialize(args, world_path);
    spartan::world_systems::Initialize();
    spartan::RegisterCarMcpCommands();
    spartan::mcp_diagnostics::Register();
    spartan::mcp_components::Register();
    editor_imgui::initialize();
    spartan::Selection::Initialize();
    SP_SUBSCRIBE_TO_EVENT(spartan::EventType::InputTicked, [](spartan::sp_variant)
    {
        if (spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible) && spartan::Input::GetKeyDown(spartan::KeyCode::F))
            if (auto* camera = spartan::World::GetCamera())
                spartan::CameraController::Get(*camera).Focus(spartan::Selection::GetSelectedEntity(), spartan::Selection::GetSelectedInstance());
    });
    spartan::gui::texture_preview = [] { return spartan::gui::TexturePreview{
        TextureViewer::GetVisualisedTextureId(), TextureViewer::GetVisualisationFlags(),
        TextureViewer::GetMipLevel(), TextureViewer::GetArrayLevel()}; };
    RegisterWidgets();
    register_panel_settings(this);
    MenuBar::Initialize(this);
    editor_mcp::Register(this);
    if (spartan::GameManifest::IsPackaged())
        start_packaged_game();
    else if (!spartan::Engine::IsStartupSmokeTest())
        GeneralWindows::Initialize(this); // welcome/update services may access the network
    else
        SP_LOG_INFO("Startup smoke test: editor initialized, entering idle loop");

    if (!spartan::GameManifest::IsPackaged() && !world_path.empty())
        spartan::World::LoadFromFile(world_path);
}

Editor::~Editor()
{
    if (auto* health = GetWidget<ProjectHealthWidget>())
    {
        health->WaitForJob();
    }
    if (auto* doctor = GetWidget<MeshDoctor>())
    {
        doctor->WaitForJobs();
    }
    game_build::shutdown();
    editor_mcp::Unregister();
    MenuBar::Shutdown();
    if (!spartan::Engine::IsStartupSmokeTest())
    {
        AssetThumbnails::Shutdown();
        WorldPreviews::Shutdown();
    }
    spartan::gui::texture_preview = nullptr;
    editor_imgui::shutdown();
    spartan::Engine::Shutdown();
}

void Editor::Tick()
{
    spartan::Timer::Reset();
    if (spartan::Engine::IsStartupSmokeTest())
    {
        for (uint32_t tick = 0; tick < 10; ++tick)
        {
            spartan::Engine::Tick();
            spartan::Timer::PostTick();
        }
        SP_LOG_INFO("Startup smoke test: completed 10 editor idle ticks");
        return;
    }
    // --bake-shaders compiles every shader the renderer creates and exits without rendering a frame, ci fills the
    // browser's wgsl cache this way on a software adapter, the renderer submits in waves so the queue has to stay idle
    if (spartan::Engine::HasArgument("--bake-shaders"))
    {
        const spartan::Stopwatch timer;
        double idle_since_ms = -1.0;
        while (timer.GetElapsedTimeMs() < 30.0 * 60.0 * 1000.0)
        {
            spartan::Window::PumpEvents();
            const bool idle = spartan::RHI_Compiler::Shaders().IsIdle();
            if (!idle)
            {
                idle_since_ms = -1.0;
            }
            else if (idle_since_ms < 0.0)
            {
                idle_since_ms = timer.GetElapsedTimeMs();
            }
            else if (timer.GetElapsedTimeMs() - idle_since_ms > 3000.0)
            {
                SP_LOG_INFO("Shader bake finished in %.1f sec", timer.GetElapsedTimeSec());
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        SP_LOG_ERROR("Shader bake timed out");
        return;
    }
    auto step_frame = [](Editor* self)
    {
        spartan::Profiler::FrameStart();
        spartan::Profiler::TimeBlockStart(
            "frame_active",
            spartan::TimeBlockType::Cpu
        );

        const bool render_editor = spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible) && (!spartan::Engine::IsHeadless() || spartan::Engine::HasArgument("--headless-ui"));
        // A requested world already has a progress task. Show the editor with
        // that task before starting the load. A player needs the world to open.
        if (!render_editor || !spartan::Window::IsSplashScreenVisible())
            spartan::World::ProcessPendingLoad();

        // Runtime HUDs also use ImGui. Keep its frame and presentation alive
        // when the editor panels are hidden.
        spartan::Renderer::SetPresentInRenderer(false);
        editor_imgui::begin_frame();
        if (!render_editor)
        {
            spartan::Input::SetBlockedByUi(false);
#if defined(_WIN32)
            VideoRecorder::DrawGameIndicator();
#endif
        }

        if (spartan::RenderThread::IsEnabled())
        {
            // Frame N simulation, physics, and UI layout run concurrently with Frame N-1 on the dedicated render thread.
            spartan::Engine::TickSimulation();

            if (render_editor)
            {
                editor_layout::begin_root(self);

                self->ForEachWidget([](Widget* widget)
                {
                    widget->Tick();
                });
                MenuBar::Tick();

                editor_layout::end_root();
                GeneralWindows::Tick();
            }
            editor_imgui::prepare_render();

            // Sync point: ensure Frame N-1 finished on the render thread before preparing Frame N resources.
            spartan::RenderThread::WaitForIdle();
            spartan::Profiler::CommitRenderThreadBlocks();

            bool can_run_async = false;
            spartan::Renderer::PrepareFrame(can_run_async);
            const bool ui_snapshot_ready = can_run_async && editor_imgui::snapshot_for_render_thread();

            if (ui_snapshot_ready)
            {
                spartan::Renderer::BeginRenderThreadHandoff();
                spartan::Profiler::BeginRenderThreadFrame();
                spartan::RenderThread::Submit([]()
                {
                    spartan::Renderer::ExecuteFrame(true);
                });
            }
            else
            {
                spartan::Renderer::ExecuteFrame(false);
                editor_imgui::render_prepared_sync();
            }

            // Physics WaitForSimulation runs after RenderThread::Submit so both PrepareFrame and ExecuteFrame overlap with PhysX.
            spartan::Engine::FinishSimulation();
        }
        else
        {
            spartan::RenderThread::WaitForIdle();
            spartan::Profiler::CommitRenderThreadBlocks();

            spartan::Engine::Tick();

            if (render_editor)
            {
                editor_layout::begin_root(self);

                self->ForEachWidget([](Widget* widget)
                {
                    widget->Tick();
                });
                MenuBar::Tick();

                editor_layout::end_root();
                GeneralWindows::Tick();
            }
            editor_imgui::render();
        }

        spartan::Profiler::TimeBlockEnd(spartan::TimeBlockType::Cpu);
        spartan::Timer::PostTick();
        spartan::Profiler::PostTick();
    };

#if defined(__EMSCRIPTEN__)
    emscripten_set_main_loop_arg(
        [](void* arg)
        {
            Editor* self = static_cast<Editor*>(arg);
            if (spartan::Window::WantsToClose())
            {
                emscripten_cancel_main_loop();
                return;
            }
            // run one frame per requestAnimationFrame without unwinding the stack every tick
            spartan::Profiler::FrameStart();
            spartan::Profiler::TimeBlockStart("frame_active", spartan::TimeBlockType::Cpu);
            spartan::World::ProcessPendingLoad();

            const bool render_editor = spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible) && (!spartan::Engine::IsHeadless() || spartan::Engine::HasArgument("--headless-ui"));
            spartan::Renderer::SetPresentInRenderer(false);
            editor_imgui::begin_frame();
            if (!render_editor)
                spartan::Input::SetBlockedByUi(false);

            spartan::Engine::Tick();

            if (render_editor)
            {
                editor_layout::begin_root(self);
                self->ForEachWidget([](Widget* widget) { widget->Tick(); });
                MenuBar::Tick();
                editor_layout::end_root();
                GeneralWindows::Tick();
            }
            editor_imgui::render();

            spartan::Profiler::TimeBlockEnd(spartan::TimeBlockType::Cpu);
            spartan::Timer::PostTick();
            spartan::Profiler::PostTick();
        },
        this,
        0,
        false
    );
#else
    while (!spartan::Window::WantsToClose())
    {
        step_frame(this);
    }
#endif
}
