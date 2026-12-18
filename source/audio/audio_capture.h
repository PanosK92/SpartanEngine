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
        static constexpr uint32_t sample_rate = 48000;
        static constexpr uint32_t channels    = 2;

        struct Mix
        {
            float game_volume;
            float microphone_volume;
            bool duck_game_audio;
        };

        AudioCapture() = default;
        AudioCapture(const AudioCapture&) = delete;
        AudioCapture& operator=(const AudioCapture&) = delete;
        ~AudioCapture();

        // The recording worker owns the streams. Read fills stereo frames and returns the mic peak.
        bool Start(bool game_audio, bool microphone, std::string& error);
        float Read(int16_t* samples, uint32_t frames, const Mix& mix);
        void Stop();

        // May run alongside Read, but not during stream creation or destruction.
        bool Pause(bool paused);

        // Called only by the game's output device, after the master limiter.
        static void SubmitGameAudio(const SDL_AudioSpec& format, const float* samples, int bytes);

    private:
        SDL_AudioStream* m_game       = nullptr;
        SDL_AudioStream* m_microphone = nullptr;
        float m_mic_peak              = 0.0f;
        float m_duck_gain             = 1.0f;
        uint32_t m_speech_hold        = 0;
    };
}
