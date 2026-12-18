/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include "widget.h"
#include "video/video_library.h"
#include "video/video_edit.h"
#include <unordered_set>

class VideoRecorder : public Widget
{
public:
    VideoRecorder(Editor* editor);
    void OnTick() override;
    void OnVisible() override { m_refresh = true; }
    void OnTickVisible() override;

    static std::string Status(ImVec4& tint);
    static void DrawGameIndicator();

private:
    void DrawCapture();
    void DrawLibrary(bool busy);
    void DrawClip(const spartan::Video::Clip& clip);
    void DrawPlayer();
    void DrawFrame(const ImVec2& box);
    void DrawNotes();
    void DrawTrim();
    void DrawMarkup();
    void OpenClip(const spartan::Video::Clip& clip, bool review);
    void Notify(const std::string& message);
    void SaveNotes();
    void Seek(double seconds);

    std::vector<spartan::Video::Clip> m_clips;
    std::unordered_set<std::string> m_selected;
    std::string m_playing, m_name, m_renaming, m_new_name, m_message;
    double m_show_until = 0;
    uint64_t m_revision = 0;
    bool m_select = false, m_focus_name = false, m_dragging = false;
    bool m_refresh = true;
    bool m_speech = false, m_waiting_for_speech = false, m_circle = false, m_dirty = false;
    float m_seek = -1.0f, m_in = 0.0f, m_out = -1.0f;
    enum class Tool { Feedback, Trim, Annotate };
    Tool m_tool = Tool::Feedback;
    spartan::Video::Notes m_notes;
    std::vector<spartan::Video::Annotation> m_marks;
};
#endif
