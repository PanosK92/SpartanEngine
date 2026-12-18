/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace spartan
{
    class RHI_Texture;

    namespace Video
    {
        // Session preferences. Never open an input device until the user starts recording.
        inline bool game_audio = true;
        inline bool microphone = false;

        bool Start(bool game_audio, bool microphone);
        void Stop();
        bool IsRecording();
        bool IsSaving();
        double Elapsed();
        std::string Error();
        bool HasRecentError();
        std::string Directory();
        std::string Path();

        struct Clip
        {
            std::string path;
            std::string name;
            std::uintmax_t bytes;
        };
        std::vector<Clip> ListRecordings();

        void Play(const std::string& path);
        void Close();
        void Pause(bool paused);
        bool IsPaused();
        bool IsPlaying();
        double Position();
        double Duration();
        void Seek(double seconds);
        RHI_Texture* Preview();

        // Only the renderer calls these. Timestamps identify the source frame,
        // even when GPU readback finishes several frames after the request.
        bool RequestFrame(uint32_t& width, uint32_t& height, uint64_t& timestamp);
        void SubmitFrame(const uint8_t* bgra, uint32_t width, uint32_t height, uint64_t timestamp);

        void Tick();
        void Shutdown();
    }
}
