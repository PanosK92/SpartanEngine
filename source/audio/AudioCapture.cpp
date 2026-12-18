/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#if defined(_WIN32) && !defined(SP_RUNTIME)
#include "AudioCapture.h"
SP_WARNINGS_OFF
#include <SDL3/SDL_audio.h>
SP_WARNINGS_ON

using namespace std;

namespace spartan
{
    namespace
    {
        constexpr SDL_AudioSpec capture_format = { SDL_AUDIO_F32, AudioCapture::channels, AudioCapture::sample_rate };
        mutex tap_mutex;
        SDL_AudioStream* game_tap = nullptr;

        // Both streams convert to the same format. Keep at most 160 ms of recent audio
        // if encoding stalls, so capture cannot grow indefinitely or drift behind video.
        void SDLCALL limit_queue(void*, SDL_AudioStream* stream, int, int)
        {
            constexpr int capacity = capture_format.freq * capture_format.channels * sizeof(float) * 160 / 1000;
            int excess = SDL_GetAudioStreamAvailable(stream) - capacity;
            while (excess > 0)
            {
                float discard[1024];
                const int bytes = SDL_GetAudioStreamData(stream, discard, min(excess, static_cast<int>(sizeof(discard))));
                if (bytes <= 0)
                    break;

                excess -= bytes;
            }
        }
    }

    AudioCapture::~AudioCapture()
    {
        Stop();
    }

    bool AudioCapture::Start(bool game_audio, bool microphone, string& error)
    {
        Stop();
        error.clear();
        if (game_audio)
        {
            m_game = SDL_CreateAudioStream(&capture_format, &capture_format);
            if (!m_game || !SDL_SetAudioStreamPutCallback(m_game, limit_queue, nullptr))
            {
                error = string("Could not capture game audio. ") + SDL_GetError();
                Stop();
                return false;
            }
        }

        if (microphone)
        {
            m_microphone = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &capture_format, limit_queue, nullptr);
            if (!m_microphone || !SDL_ResumeAudioStreamDevice(m_microphone))
            {
                error = string("Could not open the default microphone. ") + SDL_GetError();
                Stop();
                return false;
            }
        }

        if (m_game)
        {
            lock_guard<mutex> lock(tap_mutex);
            game_tap = m_game;
        }
        return true;
    }

    void AudioCapture::SubmitGameAudio(const SDL_AudioSpec& format, const float* samples, int bytes)
    {
        // Never wait for the recording worker to attach or detach its stream.
        unique_lock<mutex> lock(tap_mutex, try_to_lock);
        if (!lock || !game_tap)
            return;

        // The default output device can switch sample rates or channel layouts mid-recording.
        SDL_AudioSpec source = {};
        if (!SDL_GetAudioStreamFormat(game_tap, &source, nullptr))
            return;

        if (format.freq != source.freq || format.channels != source.channels)
        {
            if (!SDL_SetAudioStreamFormat(game_tap, &format, nullptr))
                return;
        }
        SDL_PutAudioStreamData(game_tap, samples, bytes);
    }

    void AudioCapture::Read(int16_t* samples, uint32_t frames)
    {
        // Leave room for spoken commentary in the recording without changing live playback.
        const float game_gain = m_microphone ? 0.32f : 1.0f;
        while (frames)
        {
            const uint32_t count        = min(frames, 512u);
            const int bytes             = static_cast<int>(count * channels * sizeof(float));
            float game[512 * channels]  = {};
            float voice[512 * channels] = {};
            if (m_game)
                SDL_GetAudioStreamData(m_game, game, bytes);
            if (m_microphone)
                SDL_GetAudioStreamData(m_microphone, voice, bytes);

            for (uint32_t i = 0; i < count * channels; i++)
            {
                const float mixed = game[i] * game_gain + voice[i];
                *samples++ = isfinite(mixed) ? static_cast<int16_t>(clamp(mixed, -1.0f, 1.0f) * 32767.0f) : 0;
            }
            frames -= count;
        }
    }

    void AudioCapture::Stop()
    {
        if (m_game)
        {
            {
                lock_guard<mutex> lock(tap_mutex);
                if (game_tap == m_game)
                    game_tap = nullptr;
            }
            SDL_DestroyAudioStream(m_game);
            m_game = nullptr;
        }
        if (m_microphone)
        {
            SDL_DestroyAudioStream(m_microphone);
            m_microphone = nullptr;
        }
    }
}
#endif
