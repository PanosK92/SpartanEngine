/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#if defined(_WIN32)
#include "VideoRecorder.h"
#include "../imgui/ImGui_Extension.h"
#include "file_system/FileSystem.h"
#include "io/Video.h"
#include <filesystem>

using namespace std;
using namespace spartan;
namespace ui = ImGui::EditorUi;

namespace
{
    string timecode(double seconds)
    {
        const int t = static_cast<int>(max(0.0, seconds));
        char text[32];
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
    m_size_initial = math::Vector2(ui::scaled(510), ui::scaled(392));
    m_size_min     = math::Vector2(ui::scaled(430), ui::scaled(260));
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
        tint = ImGui::Style::color_error;
        return "REC  " + timecode(Video::Elapsed()) + (Video::microphone ? "   Mic" : "") + "   F9 Stop";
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
    }
    ImGui::End();
}

void VideoRecorder::OnTick()
{
    // Closing through the toolbar bypasses the window's own close button.
    if (!m_visible && Video::IsPlaying())
        Video::Close();
}

void VideoRecorder::Refresh()
{
    m_refresh = false;
    m_clips.clear();
    error_code ec;
    for (filesystem::directory_iterator it(Video::Directory(), ec), end; !ec && it != end; it.increment(ec))
    {
        const auto& path = it->path();
        if (path.extension() != ".mp4" || !path.filename().native().starts_with(L"recording_"))
            continue;

        error_code file_error;
        const auto bytes = it->file_size(file_error);
        if (!file_error && bytes != 0)
            m_clips.push_back({path.string(), path.filename().string(), bytes});
    }
    // The timestamp in each file name sorts newest first.
    sort(m_clips.begin(), m_clips.end(), [](const Clip& a, const Clip& b) { return a.name > b.name; });
}

void VideoRecorder::OnTickVisible()
{
    const bool recording = Video::IsRecording();
    const bool saving    = Video::IsSaving();
    ImGui::BeginDisabled(saving);
    ui::push_primary_button();
    if (ImGui::Button(recording ? "Stop   F9" : saving ? "Saving..." : "Record   F9", ImVec2(ui::scaled(112), 0)))
    {
        if (recording)
            Video::Stop();
        else
            Video::Start(Video::game_audio, Video::microphone);
    }
    ui::pop_primary_button();
    ImGui::EndDisabled();
    ImGuiSp::tooltip("Start or stop recording with F9, even in fullscreen.");

    const bool busy = Video::IsRecording() || Video::IsSaving();
    ImGui::SameLine(0, ui::scaled(16));
    ImGui::BeginDisabled(busy);
    ImGui::Checkbox("Game audio", &Video::game_audio);
    ImGui::SameLine();
    ImGui::Checkbox("Microphone", &Video::microphone);
    ImGuiSp::tooltip("Record commentary from your default microphone.");
    ImGui::EndDisabled();

    ImGui::Separator();
    if (const string error = Video::Error(); !error.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::Style::color_warning);
        ImGui::TextWrapped("%s", error.c_str());
        ImGui::PopStyleColor();
    }

    if (busy)
        m_refresh = true;
    if (Video::IsPlaying())
        DrawPlayer();
    else
        DrawLibrary(busy);
}

void VideoRecorder::DrawLibrary(bool busy)
{
    ImGui::AlignTextToFramePadding();
    if (busy)
    {
        ImVec4 tint;
        const string status = Status(tint);
        recording_status(status, tint);
    }
    else
        ImGui::TextUnformatted("Recordings");
    const float folder_width = ImGui::CalcTextSize("Open folder").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + max(0.0f, ImGui::GetContentRegionAvail().x - folder_width - ui::toolbar_button_size().x - ImGui::GetStyle().ItemSpacing.x));
    ImGui::BeginDisabled(busy);
    if (ImGuiSp::icon_button(IconType::Refresh))
        m_refresh = true;
    ImGui::EndDisabled();
    ImGuiSp::tooltip("Refresh recordings");
    ImGui::SameLine();
    if (ImGui::Button("Open folder"))
        FileSystem::OpenUrl("file:///" + filesystem::path(Video::Directory()).generic_string());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", Video::Directory().c_str());

    if (!busy && m_refresh)
        Refresh();

    ImGui::BeginChild("##clips");
    if (m_clips.empty())
    {
        const char* hint = busy ? "Your clip will appear here when saved." : "Press F9 to record your first clip.";
        const ImVec2 area = ImGui::GetContentRegionAvail();
        const ImVec2 size = ImGui::CalcTextSize(hint);
        ImGui::SetCursorPos(ImVec2(max(0.0f, (area.x - size.x) / 2), max(0.0f, (area.y - size.y) / 2)));
        ImGui::TextDisabled("%s", hint);
    }
    ImGui::BeginDisabled(busy);
    for (const Clip& clip : m_clips)
    {
        ImGui::PushID(clip.name.c_str());
        const float height = ImGui::GetFrameHeight();
        if (ImGui::Selectable("##play", false, 0, ImVec2(0, height)))
        {
            m_playing = clip.name;
            m_seek = -1;
            Video::Play(clip.path);
        }
        const ImVec2 p = ImGui::GetItemRectMin();
        const ImVec2 q = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float x = p.x + ui::scaled(10);
        const float y = p.y + height * 0.5f;
        const float r = ui::scaled(5);
        draw->AddTriangleFilled(ImVec2(x, y - r), ImVec2(x + 1.6f * r, y), ImVec2(x, y + r), ui::color(ImGui::Style::color_accent_1));
        char size[32];
        snprintf(size, sizeof(size), "%.1f MB", static_cast<double>(clip.bytes) / 1.0e6);
        const float text_y = y - ImGui::GetTextLineHeight() * 0.5f;
        const float right = q.x - ui::scaled(6) - ImGui::CalcTextSize(size).x;
        draw->AddText(ImVec2(right, text_y), ui::color(ImGui::Style::color_text_muted), size);
        draw->PushClipRect(p, ImVec2(right - ui::scaled(6), q.y), true);
        draw->AddText(ImVec2(x + ui::scaled(20), text_y), ImGui::GetColorU32(ImGuiCol_Text), clip.name.c_str());
        draw->PopClipRect();
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

void VideoRecorder::DrawPlayer()
{
    if (ImGuiSp::icon_button(IconType::ArrowLeft))
    {
        Video::Close();
        return;
    }
    ImGuiSp::tooltip("Back to recordings");
    ImGui::SameLine();
    ImGui::TextUnformatted(m_playing.c_str());
    const ImVec2 area = ImGui::GetContentRegionAvail();
    const float controls_height = max(ImGui::GetFrameHeight(), ui::toolbar_button_size().y) + ImGui::GetStyle().ItemSpacing.y;
    const ImVec2 box(area.x, max(ui::scaled(48), area.y - controls_height));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(p, ImVec2(p.x + box.x, p.y + box.y), IM_COL32_BLACK, ui::scaled(5));
    if (RHI_Texture* frame = Video::Preview())
    {
        const float w = static_cast<float>(frame->GetWidth());
        const float h = static_cast<float>(frame->GetHeight());
        const float scale = min(box.x / w, box.y / h);
        const ImVec2 a(p.x + (box.x - w * scale) / 2, p.y + (box.y - h * scale) / 2);
        draw->AddImageRounded(reinterpret_cast<ImTextureID>(frame), a, ImVec2(a.x + w * scale, a.y + h * scale),
            ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, ui::scaled(4));
    }
    ImGui::Dummy(box);

    const bool paused = Video::IsPaused();
    if (ImGuiSp::icon_button(paused ? IconType::Play : IconType::Pause))
        Video::Pause(!paused);
    ImGuiSp::tooltip(paused ? "Play" : "Pause");
    ImGui::SameLine();
    const float duration = static_cast<float>(Video::Duration());
    float position = m_seek < 0 ? static_cast<float>(Video::Position()) : m_seek;
    const string counter = timecode(position) + " / " + timecode(duration);
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize(counter.c_str()).x - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::SliderFloat("##position", &position, 0, duration, "", ImGuiSliderFlags_NoInput))
        m_seek = position;
    // One seek on release avoids decoding every intermediate frame while dragging.
    if (ImGui::IsItemDeactivatedAfterEdit() && m_seek >= 0)
    {
        Video::Seek(m_seek);
        m_seek = -1;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(counter.c_str());
}
#endif
