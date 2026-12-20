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
        m_mix = {};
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

    namespace
    {
        float gain_from_db(float db)
        {
            return powf(10.0f, db / 20.0f);
        }

        float follow(float current, float target, float seconds, float time)
        {
            const float value = lerp(current, target, 1.0f - expf(-seconds / time));
            return abs(value - target) < 0.000001f ? target : value;
        }
    }

    void AudioCapture::AutoMix::Update(const float* game, float* voice, uint32_t frames, uint32_t mic_frames, const Mix& mix)
    {
        // Listen before the mic fader. Keep the two channels separate so a
        // single connected input or opposite polarities cannot hide speech.
        constexpr float high_pass = 0.01042f; // 80 Hz at 48 kHz
        constexpr float detector = 0.02329f;  // another pole at 180 Hz for the detector only
        float raw[channels] = {}, clean[channels] = {}, band[channels] = {}, difference[channels] = {};
        for (uint32_t i = 0; i < mic_frames * channels; ++i)
        {
            const uint32_t c = i % channels;
            const float v = voice[i];
            rumble[c] += high_pass * (v - rumble[c]);
            const float filtered = v - rumble[c];
            bass[c] += detector * (filtered - bass[c]);
            const float speech = filtered - bass[c];
            if (mix.level_microphone)
                voice[i] = filtered;
            raw[c] += v * v;
            clean[c] += voice[i] * voice[i];
            band[c] += speech * speech;
            const float delta = speech - previous[c];
            difference[c] += delta * delta;
            previous[c] = speech;
        }

        constexpr uint32_t confirm = sample_rate * 25 / 1000;
        constexpr uint32_t sustain = sample_rate * 420 / 1000;
        const float seconds = static_cast<float>(frames) / sample_rate;
        const uint32_t channel = band[1] > band[0] ? 1 : 0;
        const float rms = sqrtf(band[channel] / max(mic_frames, 1u));
        const bool speaking = onset == confirm;
        const float threshold = speaking ? max(0.0010f, noise_rms * 1.7f) : max(0.0018f, noise_rms * 3.0f);
        // Reject rumble and broadband hiss. Voiced sounds carry more energy
        // in the speech band than in rapid sample-to-sample fluctuations.
        const bool voiced = band[channel] > 0.05f * raw[channel] && difference[channel] < 0.14f * band[channel];
        const bool detected = voiced && rms >= threshold;
        if (detected)
        {
            // Follow the louder parts of words, not the gaps between syllables.
            const float level = sqrtf(clean[channel] / mic_frames);
            voice_rms = onset ? follow(voice_rms, level, seconds, level > voice_rms ? 0.035f : 0.28f) : level;
            onset = min(confirm, onset + mic_frames);
            hold = onset == confirm ? sustain : sample_rate * 40 / 1000;
        }
        else
        {
            // Missing mic packets age the hold but never train the noise floor.
            hold -= min(hold, frames);
            if (!hold || (mic_frames && !speaking))
                onset = 0;
            if (!onset && mic_frames)
                noise_rms = follow(noise_rms, min(rms, 0.006f), seconds, 0.30f);
        }

        // Aim for -18 dBFS on active words. Don't amplify room noise during
        // long pauses or compensate for a deliberate change of the mic fader.
        const bool active = onset == confirm;
        const float voice_db = 20.0f * log10f(max(voice_rms, 1e-6f));
        const float adjustment = mix.level_microphone && active ? clamp(-18.0f - voice_db, -15.0f, 24.0f) : 0.0f;
        // Catch the start of a phrase quickly. Once speech is established,
        // raise the gain slowly so each soft syllable doesn't cause a surge.
        float response = adjustment < mic_db ? 0.020f : 0.20f;
        if (!active)
            response = 0.075f;
        else if (!speaking && adjustment > mic_db)
            response = 0.010f;
        mic_db = follow(mic_db, adjustment, seconds, response);

        float power = 0.0f;
        for (uint32_t i = 0; i < frames * channels; ++i)
            power += game[i] * game[i];
        power *= mix.game_volume * mix.game_volume / (frames * channels);
        game_power = follow(game_power, power, seconds, power > game_power ? 0.030f : 0.35f);

        // Compare the actual recorded levels, including both manual trims.
        float target = 0.0f;
        if (active && mix.duck_game_audio && mix.game_volume > 0 && game_power > 0.0f)
        {
            const float game_db = 10.0f * log10f(max(game_power, 1e-10f));
            const float recorded_db = voice_db + mic_db + 20.0f * log10f(mix.microphone_volume);
            target = min(mix.max_reduction_db, max(3.0f, game_db - recorded_db + 8.0f));
        }
        const float ramp = target > reduction_db ? 0.015f : 0.24f;
        reduction_db = follow(reduction_db, target, seconds, mix.duck_game_audio ? ramp : 0.010f);
    }

    AudioCapture::Levels AudioCapture::Read(int16_t* samples, uint32_t frames, const Mix& mix)
    {
        constexpr uint32_t block = sample_rate / 100; // 10 ms
        const bool automatic = m_microphone && mix.microphone_volume > 0 &&
            (mix.level_microphone || (m_game && mix.duck_game_audio && mix.game_volume > 0));
        while (frames)
        {
            const uint32_t count = min(frames, block);
            const int bytes = static_cast<int>(count * channels * sizeof(float));
            float game[block * channels] = {}, voice[block * channels] = {};
            if (m_game)
                SDL_GetAudioStreamData(m_game, game, bytes);
            const int received = m_microphone ? SDL_GetAudioStreamData(m_microphone, voice, bytes) : 0;
            const uint32_t mic_frames = max(received, 0) / (channels * sizeof(float));
            for (uint32_t i = 0; i < count * channels; ++i)
            {
                if (!isfinite(game[i])) game[i] = 0.0f;
                if (!isfinite(voice[i])) voice[i] = 0.0f;
            }

            const float mic_start = gain_from_db(m_mix.mic_db);
            const float game_start = gain_from_db(-m_mix.reduction_db);
            if (automatic)
                m_mix.Update(game, voice, count, mic_frames, mix);
            else
                m_mix = {};

            // Ramp both faders over the same samples to keep the stereo image stable.
            const float mic_end = gain_from_db(m_mix.mic_db);
            const float game_end = gain_from_db(-m_mix.reduction_db);
            float peak = 0.0f;
            for (uint32_t i = 0; i < count; ++i)
            {
                const float t = static_cast<float>(i + 1) / count;
                const float mic_gain = mix.microphone_volume * lerp(mic_start, mic_end, t);
                const float game_gain = mix.game_volume * lerp(game_start, game_end, t);
                for (uint32_t c = 0; c < channels; ++c)
                {
                    const uint32_t j = i * channels + c;
                    const float mic = voice[j] * mic_gain;
                    peak = max(peak, abs(mic));
                    game[j] = game[j] * game_gain + mic;
                }
            }
            m_mic_peak = max(min(peak, 1.0f), m_mic_peak * expf(-static_cast<float>(count) / (sample_rate * 0.25f)));

            // Look ahead inside the available packet. Leave 1 dB of headroom
            // before AAC encoding without delaying audio relative to video.
            constexpr float headroom = 0.89f;
            float limit[block];
            float gain = 1.0f;
            for (uint32_t i = count; i-- > 0;)
            {
                const float level = max(abs(game[i * channels]), abs(game[i * channels + 1]));
                const float ceiling = automatic && level > headroom ? headroom / level : 1.0f;
                gain = min(ceiling, gain + 1.0f / (sample_rate * 0.004f));
                limit[i] = gain;
            }
            const float release = 1.0f - expf(-1.0f / (sample_rate * 0.12f));
            for (uint32_t i = 0; i < count; ++i)
            {
                m_mix.limiter = min(limit[i], lerp(m_mix.limiter, 1.0f, release));
                for (uint32_t c = 0; c < channels; ++c)
                {
                    const float mixed = game[i * channels + c] * m_mix.limiter;
                    *samples++ = isfinite(mixed) ? static_cast<int16_t>(clamp(mixed, -1.0f, 1.0f) * 32767.0f) : 0;
                }
            }
            frames -= count;
        }
        return { m_mic_peak, m_mix.reduction_db };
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
