/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include "widget.h"
#include "video/video.h"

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
    void DrawLibrary(bool busy);
    void DrawPlayer();

    std::vector<spartan::Video::Clip> m_clips;
    std::string m_playing;
    bool m_refresh = true;
    float m_seek = -1.0f;
};
#endif
