/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include "Widget.h"
#include <cstdint>
#include <string>
#include <vector>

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
    void Refresh();
    void DrawLibrary(bool busy);
    void DrawPlayer();

    struct Clip
    {
        std::string path;
        std::string name;
        std::uintmax_t bytes;
    };
    std::vector<Clip> m_clips;
    std::string m_playing;
    bool m_refresh = true;
    float m_seek = -1.0f;
};
#endif
