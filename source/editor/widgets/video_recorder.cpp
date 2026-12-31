/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#if defined(_WIN32)
#include "video_recorder.h"
#include "../imgui/imgui_extension.h"
#include "../imgui/source/imgui_stdlib.h"
#include "world/camera_controller.h"
#include "world/entity.h"

using namespace std;
using namespace spartan;
namespace ui = ImGui::EditorUi;

namespace
{
    constexpr float meter_width = 64;
    void mic_meter();

    string timecode(double seconds, bool precise = false)
    {
        const int t = static_cast<int>(max(0.0, seconds));
        char text[32];
        if (precise)
            snprintf(text, sizeof(text), "%02d:%02d.%02d", t / 60, t % 60, static_cast<int>((max(0.0, seconds) - t) * 100));
        else
            snprintf(text, sizeof(text), "%02d:%02d", t / 60, t % 60);
        return text;
    }

    void recording_status(const string& status, const ImVec4& tint)
    {
        const float radius = ui::scaled(4);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + radius * 5);
        ImGui::TextUnformatted(status.c_str());
        const ImVec2 p = ImGui::GetItemRectMin();
        ui::status_dot(ImGui::GetWindowDrawList(), ImVec2(p.x - radius * 3, p.y + ImGui::GetTextLineHeight() / 2), radius, tint, true);
    }
}

VideoRecorder::VideoRecorder(Editor* editor) : Widget(editor)
{
    m_title        = "Video Recorder";
    m_visible      = false;
    m_size_initial = math::Vector2(ui::scaled(640), ui::scaled(535));
    m_size_min     = math::Vector2(ui::scaled(465), ui::scaled(360));
}

string VideoRecorder::Status(ImVec4& tint)
{
    // F9 works with the panel closed. Confirm the outcome only after the writer has finished.
    static bool pending = false;
    static double show_until = 0;
    static bool saved = false;
    if (Video::IsRecording() || Video::IsSaving())
    {
        pending = true;
        if (Video::IsSaving())
        {
            tint = ImGui::Style::color_warning;
            return "Saving video...";
        }
        const bool paused = Video::IsRecordingPaused();
        tint = paused ? ImGui::Style::color_warning : ImGui::Style::color_error;
        string status = (paused ? "Paused  " : "REC  ") + timecode(Video::Elapsed());
        if (Video::IsMicrophoneActive())
            status += "   Mic";
        if (Video::HasRecentMarker())
            return status + "   Marked #" + to_string(Video::MarkerCount());
        return status + (paused ? "   F10 Resume" : "   F8 Mark   F10 Pause") + "   F9 Stop";
    }
    if (pending)
    {
        pending = false;
        saved = !Video::Path().empty();
        show_until = ImGui::GetTime() + 2.5;
    }
    if (Video::HasRecentError())
    {
        tint = ImGui::Style::color_error;
        return Video::Error();
    }
    if (ImGui::GetTime() >= show_until)
        return {};
    tint = saved ? ImGui::Style::color_ok : ImGui::Style::color_error;
    return saved ? "Video saved" : "Recording failed";
}

void VideoRecorder::DrawGameIndicator()
{
    if (Video::IsPlaying())
        Video::Close();

    ImVec4 tint;
    const string status = Status(tint);
    if (status.empty())
        return;

    // The capture pass omits this one window while keeping the game's HUD.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(ImVec2(viewport->GetCenter().x, viewport->Pos.y + ui::scaled(14)), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::SetNextWindowBgAlpha(0.85f);
    if (ImGui::Begin("##video_recording_indicator", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        recording_status(status, tint);
        if (Video::IsMicrophoneActive())
        {
            ImGui::SameLine();
            mic_meter();
        }
    }
    ImGui::End();
}

namespace
{
    enum class Action { Rename, Trash, Copy, Flag, Folder };

    bool action_button(Action action, const char* tooltip)
    {
        const float size = ImGui::GetFrameHeight();
        const bool clicked = ImGui::InvisibleButton(tooltip, ImVec2(size, size));
        const bool hot = ImGui::IsItemHovered();
        const ImVec2 p = ImGui::GetItemRectMin();
        auto* draw = ImGui::GetWindowDrawList();
        if (hot)
            draw->AddRectFilled(p, ImGui::GetItemRectMax(), ui::color(ImGui::Style::color_surface_hover), ui::scaled(4));
        const ImU32 ink = ui::color(hot ? (action == Action::Trash ? ImGui::Style::color_error : ImGui::Style::color_accent_1) : ImGui::Style::color_text_muted);
        const auto point = [&](float x, float y) { return ImVec2(p.x + size * x / 24, p.y + size * y / 24); };
        const auto line = [&](float x, float y, float a, float b) { draw->AddLine(point(x, y), point(a, b), ink, ui::scaled(1.4f)); };
        const auto box = [&](float x, float y, float a, float b) { draw->AddRect(point(x, y), point(a, b), ink, ui::scaled(1), ui::scaled(1.4f)); };
        switch (action)
        {
        case Action::Trash:
            line(5, 7, 19, 7); line(9, 5, 15, 5); box(7, 7, 17, 19);
            line(10, 10, 10, 16); line(14, 10, 14, 16);
            break;
        case Action::Rename:
            line(5, 19, 6, 15); line(6, 15, 16, 5); line(16, 5, 19, 8);
            line(19, 8, 9, 18); line(9, 18, 5, 19); line(14, 7, 17, 10);
            break;
        case Action::Copy:
            box(9, 9, 19, 19); line(5, 15, 5, 5); line(5, 5, 15, 5);
            line(15, 5, 15, 7); line(5, 15, 7, 15);
            break;
        case Action::Flag:
            line(6, 5, 6, 20); line(6, 5, 19, 5); line(19, 5, 16, 9);
            line(16, 9, 19, 13); line(19, 13, 6, 13);
            break;
        case Action::Folder:
            box(4, 8, 20, 18); line(4, 8, 4, 6); line(4, 6, 10, 6); line(10, 6, 12, 8);
            break;
        }
        ImGuiSp::tooltip(tooltip);
        return clicked;
    }

    void mic_meter()
    {
        float peak = Video::MicLevel();
        const float level = clamp(1.0f + log10f(max(peak, 0.001f)) / 3.0f, 0.0f, 1.0f);
        const float width = ui::scaled(meter_width);
        ImGui::Dummy(ImVec2(width, ImGui::GetFrameHeight()));
        const auto p = ImGui::GetItemRectMin();
        const float y = p.y + ImGui::GetFrameHeight() * 0.5f;
        for (int i = 0; i < 16; ++i)
        {
            const auto tint = i >= 15 ? ImGui::Style::color_error : i >= 13 ? ImGui::Style::color_warning : ImGui::Style::color_ok;
            const float x = p.x + i * width / 16;
            ImGui::GetWindowDrawList()->AddRectFilled({x, y - ui::scaled(5)}, {x + width / 23, y + ui::scaled(5)},
                ui::color(i < level * 16 ? tint : ImGui::Style::color_surface_hover));
        }
        ImGuiSp::tooltip("Microphone level in the recording. Red means little headroom.");
    }
}

void VideoRecorder::Notify(const string& message)
{
    m_message = message;
    m_show_until = ImGui::GetTime() + 5;
}

void VideoRecorder::OnTick()
{
    if (!m_visible && Video::IsPlaying())
        Video::Close();
    if (Video::IsRecording() || Video::IsSaving())
        m_refresh = true;
    if (m_revision != Video::LibraryRevision())
    {
        m_revision = Video::LibraryRevision();
        m_refresh = true;
        if (!m_playing.empty() && m_waiting_for_speech && !Video::Transcribing(m_playing))
        {
            // A transcript can arrive while a marker is being edited.
            m_waiting_for_speech = false;
            auto notes = Video::LoadNotes(m_playing);
            m_notes.speech = move(notes.speech);
            m_notes.speech_error = move(notes.speech_error);
        }
    }
    if (!Video::IsPlaying() && !m_playing.empty())
    {
        SaveNotes();
        m_playing.clear();
    }
}

void VideoRecorder::DrawCapture()
{
    const bool recording = Video::IsRecording();
    ImGui::BeginDisabled(Video::IsSaving());
    ui::push_primary_button();
    if (ImGui::Button(recording ? "Stop   F9" : Video::IsSaving() ? "Saving..." : "Record   F9", ImVec2(ui::scaled(108), 0)))
    {
        if (recording)
            Video::Stop();
        else
            Video::Start(Video::game_audio, Video::microphone, Video::desktop_audio);
    }
    ui::pop_primary_button();
    ImGui::EndDisabled();
    ImGuiSp::tooltip("Start or stop recording with F9, even in fullscreen.");
    ImGui::SameLine(0, ui::scaled(14));
    ImGui::BeginDisabled(Video::IsRecording() || Video::IsSaving());
    // Wrap in narrow panels. The last option also keeps room for the live mic meter and settings.
    const auto option = [](const char* label, bool* value, float reserved = 0.0f)
    {
        const float width = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label).x;
        if (ImGui::GetContentRegionAvail().x < width + reserved)
            ImGui::NewLine();
        ImGui::Checkbox(label, value);
    };
    const bool show_meter = Video::IsMicrophoneActive();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float controls_width = ui::toolbar_button_size().x + spacing + (show_meter ? ui::scaled(meter_width) + spacing : 0.0f);
    option("Game audio", &Video::game_audio);
    ImGui::SameLine();
    option("Desktop audio", &Video::desktop_audio);
    ImGuiSp::tooltip("Record what other apps are playing, such as music, a browser or a voice call. The game is not included, so it never doubles with Game audio.");
    ImGui::SameLine();
    option("Microphone", &Video::microphone);
    ImGuiSp::tooltip("Use the default microphone when recording starts.");
    ImGui::SameLine();
    option("Mouse cursor", &Video::capture_cursor, controls_width);
    ImGuiSp::tooltip("Include the mouse cursor in the recording when it is visible over the viewport.");
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (show_meter)
    {
        mic_meter();
        ImGui::SameLine();
    }
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + max(0.0f, ImGui::GetContentRegionAvail().x - ui::toolbar_button_size().x));
    if (ImGuiSp::icon_button(IconType::Gear))
        ImGui::OpenPopup("Mixer");
    ImGuiSp::tooltip("Recording levels and transcription");
    if (ImGui::BeginPopup("Mixer"))
    {
        ImGui::TextUnformatted("Recording mix");
        ImGui::Separator();
        const auto gain = [](const char* label, float& volume)
        {
            float percent = volume * 100;
            ImGui::SetNextItemWidth(ui::scaled(155));
            if (ImGui::SliderFloat(label, &percent, 0, 200, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
                volume = percent / 100;
        };
        gain("Game audio", Video::game_volume);
        gain("Desktop audio", Video::desktop_volume);
        gain("Microphone", Video::microphone_volume);
        ImGui::Checkbox("Level microphone automatically", &Video::level_microphone);
        ImGuiSp::tooltip("Raises quiet words, softens loud speech and gives the voice a warm, clear studio tone. The Microphone slider applies afterwards.");
        ImGui::Checkbox("Remove breathing", &Video::remove_breaths);
        ImGuiSp::tooltip("Fades breaths between words down to the level of the room, or to near silence with Remove background noise. Turn it off to whisper.");
        ImGui::Checkbox("Remove background noise", &Video::remove_noise);
        ImGuiSp::tooltip("Learns the steady noise of the room, such as fans and hiss, and takes it out from under your voice.");
        ImGui::Checkbox("Lower game and desktop audio while speaking", &Video::duck_game_audio);
        ImGuiSp::tooltip("Compares the game and desktop audio with your voice and lowers loud music and effects more than quiet ambience. Only affects the recording.");
        if (Video::duck_game_audio)
        {
            ImGui::SetNextItemWidth(ui::scaled(155));
            ImGui::SliderFloat("Maximum reduction", &Video::max_reduction_db, 1.0f, 36.0f, "%.0f dB", ImGuiSliderFlags_AlwaysClamp);
            ImGuiSp::tooltip("Limits how far game and desktop audio can drop below their settings. Raise this if music still covers your voice.");
            if (Video::IsMicrophoneActive())
                ImGui::TextDisabled("Current reduction  %.1f dB", Video::GameReductionDb());
        }
        bool automatic = Video::auto_transcribe;
        if (ImGui::Checkbox("Transcribe commentary automatically", &automatic))
            Video::auto_transcribe = automatic;
        ImGui::TextDisabled("Uses local Windows speech recognition.");
        ImGui::EndPopup();
    }
    if (Video::IsRecording())
    {
        const bool paused = Video::IsRecordingPaused();
        if (ImGui::Button(paused ? "Resume   F10" : "Pause   F10"))
            Video::PauseRecording(!paused);
        ImGui::SameLine();
        ImGui::BeginDisabled(paused);
        if (ImGui::Button("Mark   F8"))
            Video::AddMarker();
        ImGui::EndDisabled();
        ImGuiSp::tooltip("Save the time and camera position without interrupting the walkthrough.");
        ImGui::SameLine();
        ImGui::TextColored(paused ? ImGui::Style::color_warning : ImGui::Style::color_error, "%s  %s", paused ? "Paused" : "REC", timecode(Video::Elapsed()).c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%u markers", Video::MarkerCount());
    }
}

void VideoRecorder::OnTickVisible()
{
    if (const string note = Video::LibraryMessage(); !note.empty())
        Notify(note);
    if (Video::IsPlaying() && Video::PendingTrash())
    {
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Moving %zu to Recycle Bin", Video::PendingTrash());
        ImGui::SameLine();
        if (ImGui::SmallButton("Undo"))
            Video::UndoTrash();
    }
    if (Video::IsPlaying())
    {
        DrawPlayer();
    }
    else
    {
        DrawCapture();
        ImGui::Separator();
        if (Video::HasRecentError())
            ImGui::TextWrapped("%s", Video::Error().c_str());
        DrawLibrary(Video::IsRecording() || Video::IsSaving());
    }
}

void VideoRecorder::DrawLibrary(bool busy)
{
    if (!busy && m_refresh)
    {
        m_clips = Video::ListRecordings();
        m_refresh = false;
        erase_if(m_selected, [&](const string& path)
        {
            return none_of(m_clips.begin(), m_clips.end(), [&](const Video::Clip& clip) { return clip.path == path; });
        });
    }

    ImGui::AlignTextToFramePadding();
    ImGui::Text("Recordings  %zu", m_clips.size());
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (ImGui::SmallButton(m_select ? "Done" : "Select"))
    {
        m_select = !m_select;
        m_renaming.clear();
        m_selected.clear();
    }
    if (m_select)
    {
        ImGui::SameLine();
        if (ImGui::SmallButton(m_selected.size() == m_clips.size() ? "None" : "All"))
        {
            if (m_selected.size() == m_clips.size())
                m_selected.clear();
            else
                for (const auto& clip : m_clips)
                    m_selected.insert(clip.path);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(m_selected.empty());
        if (action_button(Action::Trash, "Move selected clips to the Recycle Bin"))
        {
            vector<Video::Clip> selected;
            for (const auto& clip : m_clips)
                if (m_selected.contains(clip.path))
                    selected.push_back(clip);
            Video::Trash(selected);
            m_selected.clear();
            m_select = false;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%zu selected", m_selected.size());
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const float actions = ImGui::GetFrameHeight() + ui::toolbar_button_size().x + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + max(0.0f, ImGui::GetContentRegionAvail().x - actions));
    if (ImGuiSp::icon_button(IconType::Refresh))
        m_refresh = true;
    ImGuiSp::tooltip("Refresh recordings");
    ImGui::SameLine();
    if (action_button(Action::Folder, "Open recordings folder") && !Video::OpenDirectory())
        Notify("Could not open the recordings folder.");

    ImGui::BeginChild("##clips", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()));
    if (m_clips.empty())
    {
        const char* hint = busy ? "Your clip will appear here when saved." : "Press F9 to record your first clip.";
        const auto area = ImGui::GetContentRegionAvail();
        const auto size = ImGui::CalcTextSize(hint);
        ImGui::SetCursorPos({max(0.0f, (area.x - size.x) / 2), max(0.0f, (area.y - size.y) / 2)});
        ImGui::TextDisabled("%s", hint);
    }
    ImGui::BeginDisabled(busy);
    ImGuiListClipper rows;
    rows.Begin(static_cast<int>(m_clips.size()));
    while (rows.Step())
    {
        for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i)
        {
            ImGui::PushID(m_clips[i].path.c_str());
            DrawClip(m_clips[i]);
            ImGui::PopID();
        }
    }
    ImGui::EndDisabled();
    ImGui::EndChild();

    if (Video::PendingTrash())
    {
        if (ImGui::Button("Undo"))
            Video::UndoTrash();
        ImGui::SameLine();
        ImGui::Text("Moving %zu to Recycle Bin", Video::PendingTrash());
    }
    else if (Video::Exporting())
        ImGui::TextDisabled("Exporting clip...");
    else if (ImGui::GetTime() < m_show_until)
        ImGui::TextWrapped("%s", m_message.c_str());
    else if (!m_clips.empty())
        ImGui::TextDisabled("Click to play or drag a clip into another app.");
}

void VideoRecorder::OpenClip(const Video::Clip& clip, bool review)
{
    m_show_until = 0;
    m_playing = clip.path;
    m_name = clip.name;
    m_notes = Video::LoadNotes(clip.path);
    m_dirty = false;
    m_tool = Tool::Feedback;
    m_waiting_for_speech = Video::Transcribing(clip.path);
    m_speech = m_notes.markers.empty() && (m_waiting_for_speech || !m_notes.speech.empty() || !m_notes.speech_error.empty());
    m_in = 0;
    m_out = m_seek = -1;
    m_marks.clear();
    m_renaming.clear();
    Video::Play(clip.path);
    if (review)
    {
        Video::Pause(true);
        if (!m_notes.markers.empty())
            Seek(m_notes.markers.front().seconds);
    }
}

void VideoRecorder::DrawClip(const Video::Clip& clip)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = ui::scaled(68);
    const float button = ImGui::GetFrameHeight();
    const float gap = ui::scaled(4);
    const bool editing = m_renaming == clip.path;
    const bool selected = m_selected.contains(clip.path);
    const float right = p.x + width - (m_select ? button + gap : editing ? ui::scaled(111) : 4 * (button + gap));
    const float thumb_width = ui::scaled(width < ui::scaled(490) ? 72.0f : 96.0f);
    const float text_x = p.x + thumb_width + gap * 3;
    const ImVec2 end(p.x + width, p.y + height);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const bool hovered = ImGui::IsMouseHoveringRect(p, end);
    if (selected || hovered)
        draw->AddRectFilled(p, end, ui::color(selected ? ImGui::Style::color_accent_dim : ImGui::Style::color_surface_hover), gap);
    draw->AddLine({p.x, end.y}, end, ImGui::GetColorU32(ImGuiCol_Separator));

    double duration = 0;
    auto* thumb = Video::Thumbnail(clip, duration);
    const float y = p.y + height / 2;
    const float h = thumb_width * 9 / 32;
    const ImVec2 a(p.x + gap, y - h), b(a.x + thumb_width, y + h);
    draw->AddRectFilled(a, b, IM_COL32_BLACK, gap);
    if (thumb)
        draw->AddImageRounded(reinterpret_cast<ImTextureID>(thumb), a, b, {0, 0}, {1, 1}, IM_COL32_WHITE, gap);
    const float x = a.x + thumb_width * 0.5f;
    const float r = ui::scaled(5);
    draw->AddCircleFilled({x, y}, r * 2.3f, IM_COL32(0, 0, 0, 160));
    draw->AddTriangleFilled({x - r * 0.65f, y - r}, {x + r, y}, {x - r * 0.65f, y + r}, IM_COL32_WHITE);
    const float line_height = ImGui::GetTextLineHeight();
    if (editing)
    {
        ImGui::SetCursorScreenPos({ text_x, y - button / 2 });
        ImGui::SetNextItemWidth(max(ui::scaled(40), right - text_x - gap));
        if (exchange(m_focus_name, false))
            ImGui::SetKeyboardFocusHere();
        const bool enter = ImGui::InputText("##name", &m_new_name, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        const bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape);
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Save") || enter)
        {
            string error;
            if (Video::RenameClip(clip, m_new_name, error))
                m_renaming.clear();
            else
                Notify(error);
        }
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Cancel") || cancel)
            m_renaming.clear();
    }
    else
    {
        draw->PushClipRect({ text_x, p.y }, { right - gap, end.y }, true);
        draw->AddText({text_x, y - line_height - gap / 2}, ImGui::GetColorU32(ImGuiCol_Text), clip.name.c_str());
        char detail[160];
        snprintf(detail, sizeof(detail), "%s   %.1f MB   %s", duration > 0 ? timecode(duration).c_str() : "--:--", clip.bytes / 1.0e6,
            Video::Transcribing(clip.path) ? "Transcribing..." : clip.date.c_str());
        draw->AddText({text_x, y + gap / 2}, ui::color(ImGui::Style::color_text_muted), detail);
        draw->PopClipRect();

        bool toggle = false;
        if (ImGui::InvisibleButton("##open", {max(1.0f, right - p.x - gap), height}))
        {
            if (m_select)
                toggle = true;
            else
                OpenClip(clip, false);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\n%s\nClick to play or drag to another app.", clip.name.c_str(), detail);
        if (!m_select && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left) && !m_dragging)
        {
            m_dragging = true;
            if (!Video::CopyClip(clip.path, true))
                Notify("Could not drag this clip.");
            // The native drag loop consumes the release event.
            ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
            ImGui::ClearActiveID();
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
            m_dragging = false;

        ImGui::SetCursorScreenPos({right, y - button / 2});
        if (m_select)
        {
            bool checked = selected;
            if (ImGui::Checkbox("##selected", &checked) || toggle)
            {
                if (selected)
                    m_selected.erase(clip.path);
                else
                    m_selected.insert(clip.path);
            }
        }
        else
        {
            if (action_button(Action::Flag, "Review markers and transcript"))
                OpenClip(clip, true);
            if (clip.markers)
            {
                const auto q = ImGui::GetItemRectMin();
                const string count = to_string(clip.markers);
                draw->AddText({ q.x + (button - ImGui::CalcTextSize(count.c_str()).x) / 2, q.y + button - gap }, ui::color(ImGui::Style::color_accent_1), count.c_str());
            }
            ImGui::SameLine(0, gap);
            if (action_button(Action::Rename, "Rename clip"))
            {
                m_renaming = clip.path;
                m_new_name = clip.name;
                m_focus_name = true;
            }
            ImGui::SameLine(0, gap);
            if (action_button(Action::Copy, "Copy video file to clipboard"))
                Notify(Video::CopyClip(clip.path, false) ? "Video copied. Paste it into a chat or folder." : "Could not copy video.");
            ImGui::SameLine(0, gap);
            if (action_button(Action::Trash, "Move clip to Recycle Bin"))
                Video::Trash({clip});
        }
    }
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy({width, height});
}

void VideoRecorder::SaveNotes()
{
    if (m_dirty && !m_playing.empty())
    {
        if (!Video::SaveNotes(m_playing, m_notes))
            Notify("Could not save edits to the notes.");
        else
            m_dirty = false;
        m_refresh = true;
    }
}

void VideoRecorder::Seek(double seconds)
{
    m_marks.clear();
    m_seek = -1;
    Video::Seek(seconds);
}

void VideoRecorder::DrawPlayer()
{
    if (ImGuiSp::icon_button(IconType::ArrowLeft))
    {
        SaveNotes();
        Video::Close();
        return;
    }
    ImGuiSp::tooltip("Back to recordings");
    ImGui::SameLine();
    if (action_button(Action::Copy, "Copy video file to clipboard"))
        Notify(Video::CopyClip(m_playing, false) ? "Video copied." : "Could not copy video.");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    // Use the title row for notifications so Save, Back and the timeline stay put.
    if (Video::HasRecentError())
        ImGui::TextColored(ImGui::Style::color_warning, "%s", Video::Error().c_str());
    else if (Video::Exporting())
        ImGui::TextDisabled("Exporting clip...");
    else if (ImGui::GetTime() < m_show_until)
        ImGui::TextUnformatted(m_message.c_str());
    else
        ImGui::TextUnformatted(m_name.c_str());

    const float duration = static_cast<float>(Video::Duration());
    if (m_out < 0 && duration > 0)
        m_out = duration;
    const auto area = ImGui::GetContentRegionAvail();
    const float row = ImGui::GetFrameHeightWithSpacing();
    const float tools = m_tool == Tool::Feedback ? max(5.0f * row, area.y * 0.37f) : 3.0f * row;
    DrawFrame({area.x, max(ui::scaled(78), area.y - tools - ImGui::GetStyle().ItemSpacing.y * 2)});

    const bool paused = Video::IsPaused();
    if (ImGuiSp::icon_button(paused ? IconType::Play : IconType::Pause))
    {
        if (paused)
        {
            m_marks.clear();
            if (m_tool == Tool::Annotate)
                m_tool = Tool::Feedback;
        }
        Video::Pause(!paused);
    }
    ImGuiSp::tooltip(paused ? "Play" : "Pause");
    ImGui::SameLine();
    float position = m_seek < 0 ? static_cast<float>(Video::Position()) : m_seek;
    const string counter = timecode(position, m_tool == Tool::Trim) + " / " + timecode(duration, m_tool == Tool::Trim);
    const float speed_width = ui::scaled(74);
    const float slider_width = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(counter.c_str()).x - speed_width - ImGui::GetStyle().ItemSpacing.x * 2;
    ImGui::SetNextItemWidth(max(1.0f, slider_width));
    if (ImGui::SliderFloat("##position", &position, 0, duration, "", ImGuiSliderFlags_NoInput))
        m_seek = position;
    if (ImGui::IsItemDeactivatedAfterEdit() && m_seek >= 0)
        Seek(m_seek);
    if (duration > 0)
    {
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const auto x = [&](double t) { return a.x + (b.x - a.x) * clamp(static_cast<float>(t) / duration, 0.0f, 1.0f); };
        auto* draw = ImGui::GetWindowDrawList();
        if (m_tool == Tool::Trim)
            draw->AddLine({x(m_in), b.y}, {x(m_out), b.y}, ui::color(ImGui::Style::color_ok), ui::scaled(3));
        for (const auto& marker : m_notes.markers)
        {
            const float at = x(marker.seconds);
            const float r = ui::scaled(4);
            draw->AddTriangleFilled({at - r, a.y}, {at + r, a.y}, {at, a.y + r * 1.4f}, ui::color(ImGui::Style::color_warning));
        }
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(counter.c_str());
    ImGui::SameLine();
    const char* labels[] = { "0.5x", "1x", "1.5x", "2x" };
    int speed = static_cast<int>(Video::PlaybackSpeed() * 2) - 1;
    ImGui::SetNextItemWidth(speed_width);
    if (ImGui::Combo("##speed", &speed, labels, 4))
        Video::SetPlaybackSpeed((speed + 1) * 0.5f);
    ImGuiSp::tooltip("Playback speed");

    const auto tab = [&](const char* label, Tool tool)
    {
        if (m_tool == tool)
            ui::push_primary_button();
        const bool clicked = ImGui::Button(label);
        if (m_tool == tool)
            ui::pop_primary_button();
        if (clicked && m_tool != tool)
        {
            SaveNotes();
            m_tool = tool;
            m_marks.clear();
            if (tool == Tool::Annotate)
                Video::Pause(true);
        }
    };
    tab("Feedback", Tool::Feedback);
    ImGui::SameLine();
    tab("Trim", Tool::Trim);
    ImGui::SameLine();
    tab("Draw", Tool::Annotate);
    ImGui::SameLine();
    if (ImGui::Button("Save PNG"))
    {
        const string file = Video::OutputPath(m_playing, "Frame", ".png");
        string error;
        if (file.empty() || !Video::SaveScreenshot(file, m_marks, error))
            Notify(error.empty() ? "Could not create a screenshot." : error);
        else
            Notify("Saved " + file.substr(file.find_last_of("/\\") + 1));
    }
    ImGuiSp::tooltip("Save the displayed frame, including any drawings, to the recordings folder.");
    ImGui::SameLine();
    if (action_button(Action::Folder, "Open recordings folder") && !Video::OpenDirectory())
        Notify("Could not open the recordings folder.");

    switch (m_tool)
    {
    case Tool::Feedback: DrawNotes(); break;
    case Tool::Trim: DrawTrim(); break;
    case Tool::Annotate: DrawMarkup(); break;
    }
}

void VideoRecorder::DrawFrame(const ImVec2& box)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(p, {p.x + box.x, p.y + box.y}, IM_COL32_BLACK, ui::scaled(5));
    RHI_Texture* frame = Video::Preview();
    if (!frame)
    {
        ImGui::Dummy(box);
        return;
    }
    const float w = static_cast<float>(frame->GetWidth());
    const float h = static_cast<float>(frame->GetHeight());
    const float scale = min(box.x / w, box.y / h);
    const ImVec2 a(p.x + (box.x - w * scale) / 2, p.y + (box.y - h * scale) / 2);
    const ImVec2 b(a.x + w * scale, a.y + h * scale);
    draw->AddImageRounded(reinterpret_cast<ImTextureID>(frame), a, b, {0, 0}, {1, 1}, IM_COL32_WHITE, ui::scaled(4));
    if (m_tool == Tool::Annotate && Video::IsPaused())
    {
        ImGui::SetCursorScreenPos(a);
        ImGui::InvisibleButton("##canvas", ImVec2(b.x - a.x, b.y - a.y));
        if (ImGui::IsItemHovered())
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemActive())
        {
            const auto cursor = ImGui::GetMousePos();
            const float x = clamp((cursor.x - a.x) / (b.x - a.x), 0.0f, 1.0f);
            const float y = clamp((cursor.y - a.y) / (b.y - a.y), 0.0f, 1.0f);
            if (ImGui::IsItemActivated())
                m_marks.push_back({m_circle, x, y, x, y});
            if (!m_marks.empty())
            {
                m_marks.back().x2 = x;
                m_marks.back().y2 = y;
            }
        }
        draw->PushClipRect(a, b, true);
        const float thickness = max(1.5f, 0.004f * h * scale);
        constexpr ImU32 ink = IM_COL32(255, 211, 64, 255);
        for (const auto& mark : m_marks)
        {
            const ImVec2 start(a.x + mark.x1 * w * scale, a.y + mark.y1 * h * scale);
            const ImVec2 end(a.x + mark.x2 * w * scale, a.y + mark.y2 * h * scale);
            if (mark.circle)
                draw->AddCircle(start, hypot(end.x - start.x, end.y - start.y), ink, 0, thickness);
            else
            {
                draw->AddLine(start, end, ink, thickness);
                const float angle = atan2(start.y - end.y, start.x - end.x);
                const float length = 0.026f * h * scale;
                for (float delta : {-0.5f, 0.5f})
                    draw->AddLine(end, {end.x + length * cos(angle + delta), end.y + length * sin(angle + delta)}, ink, thickness);
            }
        }
        draw->PopClipRect();
        ImGui::SetCursorScreenPos(p);
    }
    ImGui::Dummy(box);
}

void VideoRecorder::DrawMarkup()
{
    if (ImGui::RadioButton("Arrow", !m_circle))
        m_circle = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Circle", m_circle))
        m_circle = true;
    ImGui::SameLine();
    ImGui::BeginDisabled(m_marks.empty());
    if (ImGui::Button("Undo stroke"))
        m_marks.pop_back();
    ImGui::EndDisabled();
    ImGuiSp::tooltip("Drag on a paused frame. Moving to a different frame clears the drawing.");
}

void VideoRecorder::DrawTrim()
{
    const float t = static_cast<float>(Video::Position());
    const float duration = static_cast<float>(Video::Duration());
    ImGui::BeginDisabled(t >= m_out);
    if (ImGui::Button("Set in"))
        m_in = t;
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextUnformatted(timecode(m_in, true).c_str());
    ImGui::SameLine();
    ImGui::BeginDisabled(t <= m_in);
    if (ImGui::Button("Set out"))
        m_out = t;
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextUnformatted(timecode(m_out, true).c_str());
    ImGui::SameLine();
    if (ImGui::Button("Reset"))
    {
        m_in = 0;
        m_out = duration;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(Video::Exporting() || m_out <= m_in || duration <= 0);
    ui::push_primary_button();
    if (ImGui::Button("Save clip") && !Video::Extract(m_playing, m_in, m_out))
        Notify("Could not start export.");
    ui::pop_primary_button();
    ImGui::EndDisabled();
    ImGuiSp::tooltip("Save this range as a new MP4 and keep the original.");
}

void VideoRecorder::DrawNotes()
{
    const bool processing = Video::Transcribing(m_playing);
    if (ImGui::RadioButton("Markers", !m_speech))
        m_speech = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Transcript", m_speech))
        m_speech = true;
    ImGui::SameLine();
    if (!m_speech)
    {
        if (action_button(Action::Flag, "Mark this time"))
        {
            Video::Marker marker;
            marker.seconds = Video::Position();
            marker.text = "Moment " + to_string(m_notes.markers.size() + 1);
            const auto it = upper_bound(m_notes.markers.begin(), m_notes.markers.end(), marker.seconds,
                [](double t, const auto& mark) { return t < mark.seconds; });
            m_notes.markers.insert(it, move(marker));
            m_dirty = true;
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("Copy feedback"))
    {
        vector<pair<double, string>> lines;
        for (const auto& marker : m_notes.markers)
            lines.emplace_back(marker.seconds, marker.text);
        for (const auto& segment : m_notes.speech)
            if (segment.feedback)
                lines.emplace_back(segment.seconds, segment.text);
        sort(lines.begin(), lines.end());
        string text = m_name;
        for (const auto& [seconds, line] : lines)
            text += "\n" + timecode(seconds) + "  " + line;
        if (lines.empty())
            Notify("Add a marker or check a task in Transcript first.");
        else
        {
            ImGui::SetClipboardText(text.c_str());
            Notify("Copied " + to_string(lines.size()) + " timestamped notes.");
        }
    }
    ImGuiSp::tooltip("Copy markers and checked transcript lines in time order.");
    if (!m_speech && processing)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Transcribing...");
    }

    ImGui::BeginChild("##notes");
    if (m_speech)
    {
        if (processing)
            ImGui::TextDisabled("Transcribing locally...");
        else if (m_notes.speech.empty() || !m_notes.speech_error.empty())
        {
            if (!m_notes.speech_error.empty())
                ImGui::TextWrapped("%s", m_notes.speech_error.c_str());
            if (ImGui::Button("Transcribe"))
            {
                m_waiting_for_speech = Video::Transcribe(m_playing);
                if (!m_waiting_for_speech)
                    Notify("Transcription queue is busy. Please try again later.");
            }
            ImGuiSp::tooltip("Recognize the clip's audio locally using Windows speech recognition.");
        }
        if (!m_notes.speech.empty() && !m_waiting_for_speech)
        {
            ImGui::TextDisabled("Checked lines are suggested tasks. Edit before sharing.");
            ImGuiListClipper rows;
            rows.Begin(static_cast<int>(m_notes.speech.size()));
            while (rows.Step())
            {
                for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i)
                {
                    auto& line = m_notes.speech[i];
                    ImGui::PushID(i);
                    if (ImGui::Button(timecode(line.seconds).c_str()))
                        Seek(line.seconds);
                    ImGui::SameLine();
                    if (ImGui::Checkbox("##task", &line.feedback))
                        m_dirty = true;
                    ImGuiSp::tooltip("Include in copied feedback");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(-1);
                    if (ImGui::InputText("##line", &line.text))
                        m_dirty = true;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", line.text.c_str());
                    ImGui::PopID();
                }
            }
        }
    }
    else
    {
        if (m_notes.markers.empty())
            ImGui::TextDisabled("Press F8 during recording to mark a camera position.");
        for (size_t i = 0; i < m_notes.markers.size(); ++i)
        {
            auto& m = m_notes.markers[i];
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Button(timecode(m.seconds).c_str()))
                Seek(m.seconds);
            ImGui::SameLine();
            const float controls = ImGui::GetFrameHeight() + (m.camera ? ui::toolbar_button_size().x : 0) + ImGui::GetStyle().ItemSpacing.x * 2;
            ImGui::SetNextItemWidth(max(1.0f, ImGui::GetContentRegionAvail().x - controls));
            if (ImGui::InputText("##text", &m.text))
                m_dirty = true;
            if (m.camera)
            {
                ImGui::SameLine();
                Camera* camera = World::IsLoadingFromFile() ? nullptr : World::GetCamera();
                const bool available = camera && !Engine::IsFlagSet(EngineMode::Playing) && !World::GetActiveCameraOverride() && m.world == World::GetFilePath();
                ImGui::BeginDisabled(!available);
                if (ImGuiSp::icon_button(IconType::Camera))
                {
                    Video::Pause(true);
                    Seek(m.seconds);
                    CameraController::Get(*camera).ResetFpsMotion();
                    camera->GetEntity()->SetPosition(m.position);
                    camera->GetEntity()->SetRotation(m.rotation);
                    camera->RefreshMatrices();
                    Notify("Moved editor camera to " + timecode(m.seconds));
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip(available ? "Go to camera position in %s" : "Stop Play and open %s in the editor first.", m.world.c_str());
            }
            ImGui::SameLine();
            const bool remove = action_button(Action::Trash, "Remove marker");
            ImGui::PopID();
            if (remove)
            {
                m_notes.markers.erase(m_notes.markers.begin() + i);
                m_dirty = true;
                break;
            }
        }
    }
    ImGui::EndChild();
    if (!ImGui::IsAnyItemActive())
        SaveNotes();
}
#endif
