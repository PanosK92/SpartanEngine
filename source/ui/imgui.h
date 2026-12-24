/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
struct ImDrawList;
struct ImFont;
struct ImVec2;
namespace spartan::gui
{
    inline ImFont* font_normal = nullptr;
    inline ImFont* font_bold = nullptr;
    inline ImFont* font_mono = nullptr;
    inline ImFont* font_mono_medium = nullptr;
    void initialize(bool editor = true);
    void shutdown();
    void begin_frame();
    void render();

    // dedicated render thread split:
    // prepare_render() finalizes ImGui::Render() on the main thread (runs overlapped with previous frame's render thread)
    // snapshot_for_render_thread() copies UI buffers/commands at the sync point (returns true if safe to run async)
    // execute_render_on_render_thread() acquires swapchain, records UI draws, and presents on the render thread
    void prepare_render();
    bool snapshot_for_render_thread();
    void execute_render_on_render_thread();
    void render_prepared_sync();

    // The game's own UI: HUD, menus, maps and in-game panels. It sits over the 3D view and under the editor's floating
    // panels, and video recordings always include it. The editor's UI, drawn with plain ImGui, is never recorded.
    // Draw straight into the list, or open a window with begin_game_window and close it with ImGui::End. Popups,
    // tooltips and child windows opened from a game window belong to the game too. Both need an open ImGui frame.
    ImDrawList* game_draw_list();
    bool begin_game_window(const char* name, bool* open = nullptr, int flags = 0);

    // frosts a screen rectangle of the current window, for windows without a background that draw their own panels
    void glass_pane(const ImVec2& min, const ImVec2& max, float rounding, float alpha = 1.0f);
}
