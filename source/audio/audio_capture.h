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

        AudioCapture() = default;
        AudioCapture(const AudioCapture&) = delete;
        AudioCapture& operator=(const AudioCapture&) = delete;
        ~AudioCapture();

        // Called on the recording worker. Read always fills the requested stereo frames.
        bool Start(bool game_audio, bool microphone, std::string& error);
        void Read(int16_t* samples, uint32_t frames);
        void Stop();

        // Called only by the game's output device, after the master limiter.
        static void SubmitGameAudio(const SDL_AudioSpec& format, const float* samples, int bytes);

    private:
        SDL_AudioStream* m_game       = nullptr;
        SDL_AudioStream* m_microphone = nullptr;
    };
}
