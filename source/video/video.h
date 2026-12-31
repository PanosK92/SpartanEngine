/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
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
        inline bool desktop_audio = false; // other apps can carry private calls, so this is opt-in
        inline bool capture_cursor = true;
        inline bool duck_game_audio = true;
        inline bool level_microphone = true;
        inline bool remove_breaths = true;
        inline bool remove_noise = true;
        inline float max_reduction_db = 24.0f;
        inline float game_volume = 1.0f;
        inline float microphone_volume = 1.0f;
        inline float desktop_volume = 1.0f;
        inline std::atomic<bool> auto_transcribe = true;

        bool Start(bool game_audio, bool microphone, bool desktop_audio = false);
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

        // Keep the cursor and timestamp with the source frame until GPU readback completes.
        struct CursorSnapshot;
        struct FrameRequest
        {
            uint32_t width = 0, height = 0;
            uint32_t source_width = 0, source_height = 0; // size to draw the game at before it is converted
            uint32_t stride = 0; // bytes per NV12 row, aligned for a direct GPU readback
            uint64_t timestamp = 0;
            std::shared_ptr<CursorSnapshot> cursor;
        };

        // Frames that can wait for the encoder before new ones are skipped.
        constexpr uint32_t queue_max = 8;
        bool RequestFrame(FrameRequest& request);
        void SubmitFrame(std::shared_ptr<const uint8_t> nv12, const FrameRequest& request);

        void Tick();
        void Shutdown();
    }
}
