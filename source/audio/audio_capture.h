/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cstdint>
#include <string>

struct SDL_AudioSpec;
struct SDL_AudioStream;

namespace spartan
{
    class AudioCapture
    {
    public:
        static constexpr uint32_t sample_rate   = 48000;
        static constexpr uint32_t channels      = 2;
        static constexpr uint32_t packet_frames = sample_rate / 50; // 20 ms

        struct Mix
        {
            float game_volume;
            float microphone_volume;
            bool duck_game_audio;
            float max_reduction_db;
            bool level_microphone = true;
        };

        struct Levels
        {
            float mic_peak;
            float reduction_db;
        };

        AudioCapture() = default;
        AudioCapture(const AudioCapture&) = delete;
        AudioCapture& operator=(const AudioCapture&) = delete;
        ~AudioCapture();

        // The recording worker owns the streams. Read fills stereo frames and returns the meter levels.
        bool Start(bool game_audio, bool microphone, std::string& error);
        Levels Read(int16_t* samples, uint32_t frames, const Mix& mix);
        void Stop();

        // May run alongside Read, but not during stream creation or destruction.
        bool Pause(bool paused);

        // Called only by the game's output device, after the master limiter.
        static void SubmitGameAudio(const SDL_AudioSpec& format, const float* samples, int bytes);

    private:
        struct AutoMix
        {
            // Returns true for the first packet of a new phrase.
            bool Update(const float* game, float* voice, uint32_t frames, uint32_t mic_frames, const Mix& mix);

            float rumble[channels] = {};
            float bass[channels] = {};
            float presence_low[channels] = {};
            float previous[channels] = {};
            float noise_rms = 0.0004f;
            float voice_rms = 0.0f;
            float game_power = 0.0f;
            float mic_db = 0.0f;
            float reduction_db = 0.0f;
            float limiter = 1.0f;
            uint32_t onset = 0;
            uint32_t hold = 0;
        };

        SDL_AudioStream* m_game       = nullptr;
        SDL_AudioStream* m_microphone = nullptr;
        float m_mic_peak              = 0.0f;
        AutoMix m_mix;
    };
}
