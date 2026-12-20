/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "../math/quaternion.h"

namespace spartan
{
    class RHI_Texture;

    namespace Video
    {
        // Session preferences. Never open an input device until the user starts recording.
        inline bool game_audio = true;
        inline bool microphone = true;
        inline bool duck_game_audio = true;
        inline bool level_microphone = true;
        inline float max_reduction_db = 24.0f;
        inline float game_volume = 1.0f;
        inline float microphone_volume = 1.0f;
        inline std::atomic<bool> auto_transcribe = true;

        bool Start(bool game_audio, bool microphone);
        void Stop();
        bool IsRecording();
        bool IsSaving();
        bool IsMicrophoneActive();
        float MicLevel();
        float GameReductionDb();
        void PauseRecording(bool paused);
        bool IsRecordingPaused();
        void AddMarker();
        unsigned MarkerCount();
        bool HasRecentMarker();
        double Elapsed();
        std::string Error();
        bool HasRecentError();
        std::string Directory();
        std::string Path();

        struct Marker
        {
            double seconds = 0;
            std::string text, world;
            bool camera = false;
            math::Vector3 position;
            math::Quaternion rotation;
        };

        std::string RecordingStem();
        void SaveCapture(const std::string& path, const std::vector<Marker>& markers, bool mic);
        bool ReadThumbnail(const std::string& path, double& duration, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height);
        void TickLibrary();
        void ShutdownLibrary();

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
