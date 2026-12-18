/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include <cstdint>
#include <string>
#include <vector>

namespace spartan::Video
{
    float PlaybackSpeed();
    void SetPlaybackSpeed(float speed);

    // Top-left origin, relative to the video image. The drag runs from the
    // tail to the tip of an arrow or from the center to the edge of a circle.
    struct Annotation
    {
        bool circle = false;
        float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    };

    // The editor thread owns the currently displayed frame.
    bool CopyPreview(uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba);
    bool SaveScreenshot(const std::string& output_path, const std::vector<Annotation>& marks, std::string& error);

    // Blocking. Run on a worker. Times are in seconds. Both exports create new
    // files and leave the source recording and existing files untouched.
    bool ExportClip(const std::string& source, const std::string& output_path, double begin, double end, std::string& error);
}
#endif
