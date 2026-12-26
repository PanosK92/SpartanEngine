/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================================
#include "pch.h"
#include "imgui.h"
#include "hud.h"
#include "core/event.h"
#include "core/engine.h"
#include "imgui/implementation/imgui_rhi.h"
#include "imgui/implementation/imgui_impl_sdl3.h"
#include "input/input.h"
#include "rendering/renderer.h"
#include "rendering/render_thread.h"
#include "profiling/profiler.h"
#include "rhi/device.h"
#include "resource/resource_cache.h"
#include "window.h"
//===============================================

//= NAMESPACES =====
using namespace std;
//==================

namespace
{
    constexpr float font_size  = 14.0f;
    constexpr float font_scale = 1.0f;

    void process_event(spartan::sp_variant data)
    {
        SDL_Event* event_sdl = static_cast<SDL_Event*>(get<void*>(data));
        ImGui_ImplSDL3_ProcessEvent(event_sdl);
    }

    ImDrawList* game_list = nullptr;
    vector<const ImGuiWindow*> game_windows;

    // child windows, popups and tooltips follow the window that opened them
    bool is_game_window(const ImGuiWindow* window)
    {
        for (; window; window = window->ParentWindowInBeginStack)
        {
            if (find(game_windows.begin(), game_windows.end(), window) != game_windows.end())
            {
                return true;
            }
        }
        return false;
    }

    void begin_game_layer()
    {
        ImGui::RHI::clear_game_lists();
        game_windows.clear();
        if (!game_list)
        {
            game_list = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
            game_list->_OwnerName = "##game_ui";
        }
        game_list->_ResetForNewFrame();
        game_list->PushTexture(ImGui::GetIO().Fonts->TexRef);
        game_list->PushClipRectFullScreen();
    }

    // tells the backend which draw lists are the game's and slots the game's own list in over the 3d view and the game's windows
    void end_game_layer()
    {
        ImDrawData* draw_data = ImGui::GetDrawData();
        if (!draw_data || !game_list)
        {
            return;
        }

        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
        {
            if (window->Active && is_game_window(window))
            {
                ImGui::RHI::add_game_list(window->DrawList);
            }
        }

        const spartan::RHI_Texture* frame = spartan::Renderer::GetRenderTarget(spartan::Renderer_RenderTarget::frame_output);
        const ImTextureID frame_id        = reinterpret_cast<ImTextureID>(frame);
        const int count                   = draw_data->CmdListsCount;
        int position                      = 0;
        for (int i = 0; i < count; i++)
        {
            const ImDrawList* list = draw_data->CmdLists[i];
            const bool shows_frame = frame && any_of(list->CmdBuffer.begin(), list->CmdBuffer.end(), [frame_id](const ImDrawCmd& cmd)
            {
                return !cmd.UserCallback && !cmd.TexRef._TexData && cmd.TexRef._TexID == frame_id;
            });
            if (shows_frame || ImGui::RHI::is_game_list(list))
            {
                position = i + 1;
            }
        }

        draw_data->AddDrawList(game_list);
        if (draw_data->CmdListsCount == count)
        {
            return; // nothing was drawn
        }
        ImGui::RHI::add_game_list(game_list);
        if (position != 0)
        {
            rotate(draw_data->CmdLists.begin() + position, draw_data->CmdLists.end() - 1, draw_data->CmdLists.end());
        }
    }
}

void spartan::gui::initialize(bool editor)
{
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (editor) io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    if (editor && spartan::RHI_Device::SupportsImGuiMultiViewport() && !Engine::IsHeadless())
    {
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    }
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    io.ConfigWindowsResizeFromEdges = true;
    io.IniFilename = editor ? "settings/editor.ini" : nullptr;
    io.LogFilename = "logs/imgui_log.txt";

    const string dir_fonts =
        spartan::ResourceCache::GetResourceDirectory(
            spartan::ResourceDirectory::Fonts
        ) + "/";
    const float scaled_font_size =
        font_size *
        spartan::Window::GetDpiScale();
    ImFontConfig config;
    config.Flags |= ImFontFlags_NoLoadError;
    config.SizePixels = scaled_font_size;
    auto load_font = [&](const char* file, ImFont* fallback)
    {
        ImFont* font = io.Fonts->AddFontFromFileTTF((dir_fonts + file).c_str(), scaled_font_size, &config);
        return font ? font : fallback;
    };
    font_normal = load_font("Inter/Inter-Regular.ttf", nullptr);
    if (!font_normal)
        font_normal = io.Fonts->AddFontDefault(&config);
    config.GlyphOffset.y = -1.0f;
    font_bold        = load_font("Inter/Inter-SemiBold.ttf", font_normal);
    font_mono        = load_font("JetBrainsMono/JetBrainsMono-Regular.ttf", font_normal);
    font_mono_medium = load_font("JetBrainsMono/JetBrainsMono-Medium.ttf", font_bold);
    ImGui::GetStyle().FontScaleMain = font_scale;

    if (Engine::IsStartupSmokeTest())
    {
        io.IniFilename = nullptr;
        return; // exercise editor context/fonts without creating platform or renderer backends
    }

    SP_ASSERT_MSG(
        ImGui::RHI::InitializePlatformBackend(spartan::Window::GetHandleSDL()),
        "Failed to initialize ImGui's SDL backend"
    );
    ImGui::RHI::Initialize();

    SP_SUBSCRIBE_TO_EVENT(
        spartan::EventType::Sdl,
        SP_EVENT_HANDLER_VARIANT_STATIC(process_event)
    );
}

void spartan::gui::shutdown()
{
    if (!ImGui::GetCurrentContext())
    {
        return;
    }

    // the hidden editor never lays out its panels, saving would clobber the user's layout
    if (spartan::Engine::IsHeadless())
    {
        ImGui::GetIO().IniFilename = nullptr;
    }

    RenderThread::WaitForIdle();
    hud::release_images();
    if (game_list)
    {
        IM_DELETE(game_list);
        game_list = nullptr;
    }
    if (!Engine::IsStartupSmokeTest())
    {
        ImGui::RHI::shutdown();
        ImGui_ImplSDL3_Shutdown();
    }
    ImGui::DestroyContext();
}

void spartan::gui::glass_pane(const ImVec2& min, const ImVec2& max, const float rounding, const float alpha)
{
    ImGui::RHI::add_glass_pane(min, max, rounding, alpha);
}

ImDrawList* spartan::gui::game_draw_list()
{
    return game_list;
}

bool spartan::gui::begin_game_window(const char* name, bool* open, const int flags)
{
    const bool visible = ImGui::Begin(name, open, flags);
    game_windows.push_back(ImGui::GetCurrentWindow());
    return visible;
}

void spartan::gui::begin_frame()
{
    ImGui::RHI::clear_glass_panes();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    begin_game_layer();

    if (spartan::Engine::IsHeadless())
    {
        ImGui::GetIO().WantSaveIniSettings = false;
    }

    const ImGuiIO& io = ImGui::GetIO();
    spartan::Input::SetBlockedByUi(io.WantTextInput);
    if (!spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible))
    {
        spartan::Input::SetEditorViewportOffset(spartan::math::Vector2::Zero);
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        spartan::Input::SetMouseIsInViewport(ImGui::IsMouseHoveringRect(viewport->Pos,
            ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y), false));
    }
}

void spartan::gui::prepare_render()
{
    if (!spartan::Engine::IsFlagSet(spartan::EngineMode::EditorVisible))
    {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::GetBackgroundDrawList()->AddImage(
            reinterpret_cast<ImTextureID>(spartan::Renderer::GetRenderTarget(spartan::Renderer_RenderTarget::frame_output)),
            viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y));
    }
    {
        spartan::ScopedTimeBlock block("ui_layout");
        ImGui::Render();
        end_game_layer();
    }
}

bool spartan::gui::snapshot_for_render_thread()
{
    // detached multi-viewport OS windows must update/render on the main thread (SDL/Win32 HWNDs)
    const bool viewports_enabled = (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0;
    if (viewports_enabled && ImGui::GetPlatformIO().Viewports.Size > 1)
    {
        return false;
    }

    const bool ready = ImGui::RHI::prepare_main_window(ImGui::GetDrawData(), true);
    // ImGui requires one update even with only the main viewport. The sync fallback handles failed snapshots.
    if (ready && viewports_enabled)
    {
        ImGui::UpdatePlatformWindows();
    }

    return ready;
}

void spartan::gui::execute_render_on_render_thread()
{
    spartan::ScopedTimeBlock time_block("spartan::gui::render");
    {
        spartan::ScopedTimeBlock block("ui_acquire");
        spartan::RHI_Device::AcquireSwapChainImage();
    }
    bool ui_rendered = false;
    {
        spartan::ScopedTimeBlock block("ui_record");
        ui_rendered = ImGui::RHI::execute_main_window();
        spartan::Renderer::CaptureWithoutUi();
    }

    const spartan::RHI_Work submitted = spartan::RHI_Device::EndFrame();
    spartan::Renderer::SetFrameCompletion(submitted.timeline.get(), submitted.value);
    spartan::Renderer::FinalizeScreenshotReadback();
    (void)ui_rendered;
}

void spartan::gui::render_prepared_sync()
{
    spartan::ScopedTimeBlock time_block("spartan::gui::render");
    {
        spartan::ScopedTimeBlock block("ui_acquire");
        spartan::RHI_Device::AcquireSwapChainImage();
    }
    bool ui_rendered = false;
    {
        spartan::ScopedTimeBlock block("ui_record");
        ui_rendered = ImGui::RHI::render(ImGui::GetDrawData());
        spartan::Renderer::CaptureWithoutUi();
    }

    if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
    {
        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();
    }

    const spartan::RHI_Work submitted = spartan::RHI_Device::EndFrame();
    spartan::Renderer::SetFrameCompletion(submitted.timeline.get(), submitted.value);
    spartan::Renderer::FinalizeScreenshotReadback();

    // only dismiss the splash screen and show the main window once a real ui frame has actually been drawn, presented, and completed on the gpu
    if (spartan::Renderer::CanCompleteFirstFrame() && spartan::Renderer::GetFrameNumber() >= 1 && (ui_rendered || spartan::Engine::IsHeadless()))
    {
        if (submitted.timeline && submitted.value > 0)
        {
            submitted.timeline->Wait(UINT64_MAX, submitted.value);
        }
        spartan::Renderer::NotifyFirstFrameCompleted();
    }
}

void spartan::gui::render()
{
    prepare_render();
    render_prepared_sync();
}
