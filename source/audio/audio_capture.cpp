/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#ifdef _WIN32
#include "audio_capture.h"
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
        m_mic_peak = 0.0f;
        m_duck_gain = 1.0f;
        m_speech_hold = 0;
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
                error = string("Could not open the default microphone. Check your device or uncheck Microphone. ") + SDL_GetError();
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

    bool AudioCapture::Pause(bool paused)
    {
        // Suspend the sources immediately, preserving the last samples leading up
        // to the pause even if the writer is still busy compressing a frame.
        if (m_microphone && !(paused ? SDL_PauseAudioStreamDevice(m_microphone) : SDL_ResumeAudioStreamDevice(m_microphone)))
            return false;
        if (m_game)
        {
            lock_guard lock(tap_mutex);
            game_tap = paused ? nullptr : m_game;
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

    float AudioCapture::Read(int16_t* samples, uint32_t frames, const Mix& mix)
    {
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

            // Detect speech on the mic alone. Hold across gaps between syllables and
            // ramp both channels together so the mix doesn't click or pan.
            float energy = 0.0f;
            float peak = 0.0f;
            for (uint32_t i = 0; i < count * channels; ++i)
            {
                voice[i] *= mix.microphone_volume;
                energy += voice[i] * voice[i];
                peak = max(peak, abs(voice[i]));
            }
            const float seconds = static_cast<float>(count) / sample_rate;
            m_mic_peak = max(min(peak, 1.0f), m_mic_peak * expf(-seconds / 0.25f));
            if (!mix.duck_game_audio || mix.microphone_volume == 0.0f)
                m_speech_hold = 0;
            else if (energy > count * channels * 0.015f * 0.015f) // about -36 dBFS RMS
                m_speech_hold = sample_rate / 5;
            else
                m_speech_hold -= min(m_speech_hold, count);

            const float target = m_speech_hold ? 0.32f : 1.0f;
            const float ramp = target < m_duck_gain ? 0.006f : 0.25f;
            const float step = (target - m_duck_gain) * (1.0f - expf(-seconds / ramp)) / count;
            for (uint32_t i = 0; i < count; ++i)
            {
                m_duck_gain += step;
                for (uint32_t c = 0; c < channels; ++c)
                {
                    const uint32_t j = i * channels + c;
                    const float mixed = game[j] * mix.game_volume * m_duck_gain + voice[j];
                    *samples++ = isfinite(mixed) ? static_cast<int16_t>(clamp(mixed, -1.0f, 1.0f) * 32767.0f) : 0;
                }
            }
            frames -= count;
        }
        return m_mic_peak;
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
