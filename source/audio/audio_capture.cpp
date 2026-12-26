/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#ifdef _WIN32
#include "audio_capture.h"
#include <future>
#include <immintrin.h>
#include <thread>
SP_WARNINGS_OFF
#include <SDL3/SDL_audio.h>
#include <Windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>
SP_WARNINGS_ON
#pragma comment(lib, "mmdevapi.lib")

using namespace std;
using Microsoft::WRL::ComPtr;

namespace spartan
{
    namespace
    {
        constexpr SDL_AudioSpec capture_format = { SDL_AUDIO_F32, AudioCapture::channels, AudioCapture::sample_rate };
        mutex tap_mutex;
        SDL_AudioStream* game_tap = nullptr;

        // Both streams convert to the same format. Keep at most 500 ms of recent audio, so a slow
        // video frame on the encoder thread cannot punch holes in the sound. Read catches up afterwards.
        void SDLCALL limit_queue(void*, SDL_AudioStream* stream, int, int)
        {
            constexpr int capacity = capture_format.freq * capture_format.channels * sizeof(float) / 2;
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

    // Windows mixes every other process into a virtual loopback device. It follows the
    // default output and keeps working when the user switches headphones.
    class AudioCapture::DesktopSource
    {
    public:
        bool Start(SDL_AudioStream* stream)
        {
            promise<HRESULT> opened;
            future<HRESULT> result = opened.get_future();
            m_worker = jthread([this, stream, opened = move(opened)](stop_token stop) mutable { Run(stop, stream, opened); });
            return SUCCEEDED(result.get());
        }

        void Pause(bool paused)
        {
            m_paused = paused;
        }

    private:
        struct Activation : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Microsoft::WRL::FtmBase, IActivateAudioInterfaceCompletionHandler>
        {
            HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

            ~Activation()
            {
                CloseHandle(done);
            }

            STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation*) override
            {
                SetEvent(done);
                return S_OK;
            }
        };

        static HRESULT Open(HANDLE packet_ready, ComPtr<IAudioClient>& client, ComPtr<IAudioCaptureClient>& capture)
        {
            AUDIOCLIENT_ACTIVATION_PARAMS source = {};
            source.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
            source.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
            source.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
            PROPVARIANT parameters = {};
            parameters.vt = VT_BLOB;
            parameters.blob.cbSize = sizeof(source);
            parameters.blob.pBlobData = reinterpret_cast<BYTE*>(&source);

            ComPtr<Activation> activation = Microsoft::WRL::Make<Activation>();
            ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
            HRESULT result = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &parameters, activation.Get(), &operation);
            if (FAILED(result))
                return result;
            if (WaitForSingleObject(activation->done, 3000) != WAIT_OBJECT_0)
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

            HRESULT activated = E_FAIL;
            ComPtr<IUnknown> device;
            if (FAILED(result = operation->GetActivateResult(&activated, &device)) || FAILED(result = activated) || FAILED(result = device.As(&client)))
                return result;

            WAVEFORMATEX format = {};
            format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            format.nChannels = channels;
            format.nSamplesPerSec = sample_rate;
            format.wBitsPerSample = 32;
            format.nBlockAlign = channels * sizeof(float);
            format.nAvgBytesPerSec = sample_rate * format.nBlockAlign;
            constexpr REFERENCE_TIME buffer_duration = 200000; // 20 ms
            if (FAILED(result = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, buffer_duration, 0, &format, nullptr)) ||
                FAILED(result = client->SetEventHandle(packet_ready)) || FAILED(result = client->GetService(IID_PPV_ARGS(&capture))))
                return result;
            return client->Start();
        }

        HRESULT Drain(IAudioCaptureClient* capture, SDL_AudioStream* stream, vector<float>& silence)
        {
            while (true)
            {
                BYTE* samples = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                const HRESULT result = capture->GetBuffer(&samples, &frames, &flags, nullptr, nullptr);
                if (result != S_OK)
                    return result == AUDCLNT_S_BUFFER_EMPTY ? S_OK : result;

                // Keep reading while paused so old audio cannot surface after a resume.
                if (!m_paused)
                {
                    const bool silent = flags & AUDCLNT_BUFFERFLAGS_SILENT;
                    if (silent)
                        silence.resize(max<size_t>(silence.size(), frames * channels));
                    SDL_PutAudioStreamData(stream, silent ? static_cast<const void*>(silence.data()) : samples, static_cast<int>(frames * channels * sizeof(float)));
                }
                capture->ReleaseBuffer(frames);
            }
        }

        void Run(stop_token stop, SDL_AudioStream* stream, promise<HRESULT>& opened)
        {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const HANDLE packet_ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            {
                ComPtr<IAudioClient> client;
                ComPtr<IAudioCaptureClient> capture;
                vector<float> silence;
                HRESULT result = Open(packet_ready, client, capture);
                const bool started = SUCCEEDED(result);
                if (!started)
                    SP_LOG_WARNING("Desktop audio capture failed to start (Windows error 0x%08lX).", static_cast<unsigned long>(result));
                opened.set_value(result);
                while (SUCCEEDED(result) && !stop.stop_requested())
                {
                    WaitForSingleObject(packet_ready, 20);
                    result = Drain(capture.Get(), stream, silence);
                }
                if (started && FAILED(result))
                    SP_LOG_WARNING("Desktop audio stopped during the recording (Windows error 0x%08lX).", static_cast<unsigned long>(result));
                if (started)
                    client->Stop();
            }
            CloseHandle(packet_ready);
            if (SUCCEEDED(com))
                CoUninitialize();
        }

        atomic<bool> m_paused = true;
        jthread m_worker;
    };

    AudioCapture::AudioCapture() = default;

    AudioCapture::~AudioCapture()
    {
        Stop();
    }

    bool AudioCapture::Start(bool game_audio, bool microphone, bool desktop_audio, string& error)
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

        if (desktop_audio)
        {
            m_desktop = SDL_CreateAudioStream(&capture_format, &capture_format);
            m_desktop_source = make_unique<DesktopSource>();
            if (!m_desktop || !SDL_SetAudioStreamPutCallback(m_desktop, limit_queue, nullptr) || !m_desktop_source->Start(m_desktop))
            {
                error = "Could not capture desktop audio. It needs Windows 10 version 2004 or newer. Uncheck Desktop audio to record without it.";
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
        if (m_desktop_source)
            m_desktop_source->Pause(false);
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
        if (m_desktop_source)
            m_desktop_source->Pause(paused);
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

        // Counts are multiples of 8.
        float dot(const float* a, const float* b, uint32_t count)
        {
            __m128 low = _mm_setzero_ps(), high = _mm_setzero_ps();
            for (uint32_t i = 0; i < count; i += 8)
            {
                low  = _mm_add_ps(low, _mm_mul_ps(_mm_loadu_ps(a + i), _mm_loadu_ps(b + i)));
                high = _mm_add_ps(high, _mm_mul_ps(_mm_loadu_ps(a + i + 4), _mm_loadu_ps(b + i + 4)));
            }
            float sum[4];
            _mm_storeu_ps(sum, _mm_add_ps(low, high));
            return sum[0] + sum[1] + sum[2] + sum[3];
        }

        void add_scaled(float* destination, const float* source, float scale, uint32_t count)
        {
            const __m128 factor = _mm_set1_ps(scale);
            for (uint32_t i = 0; i < count; i += 4)
                _mm_storeu_ps(destination + i, _mm_add_ps(_mm_loadu_ps(destination + i), _mm_mul_ps(factor, _mm_loadu_ps(source + i))));
        }
    }

    bool AudioCapture::AutoMix::Update(const float* background, float* voice, uint32_t frames, uint32_t mic_frames, const Mix& mix)
    {
        // Listen before the mic fader. Keep the two channels separate so a
        // single connected input or opposite polarities cannot hide speech.
        constexpr float high_pass = 0.01042f; // 80 Hz at 48 kHz
        constexpr float detector = 0.02329f;  // another pole at 180 Hz for the detector only
        constexpr float presence = 0.2696f;   // 2.4 kHz at 48 kHz
        float raw[channels] = {}, clean[channels] = {}, band[channels] = {}, difference[channels] = {};
        float isolated[packet_frames * channels];
        for (uint32_t i = 0; i < mic_frames * channels; ++i)
        {
            const uint32_t c = i % channels;
            const float v = voice[i];
            rumble[c] += high_pass * (v - rumble[c]);
            const float filtered = v - rumble[c];
            bass[c] += detector * (filtered - bass[c]);
            const float speech = filtered - bass[c];
            isolated[i] = speech;
            if (mix.level_microphone)
            {
                // Lift consonants by up to 2.5 dB without making the detector more sensitive to hiss.
                presence_low[c] += presence * (filtered - presence_low[c]);
                voice[i] = filtered + 0.39f * (filtered - presence_low[c]);
            }
            raw[c] += v * v;
            clean[c] += voice[i] * voice[i];
            band[c] += speech * speech;
            const float delta = speech - previous[c];
            difference[c] += delta * delta;
            previous[c] = speech;
        }

        constexpr uint32_t sustain = sample_rate * 420 / 1000;
        const float seconds = static_cast<float>(frames) / sample_rate;
        const uint32_t channel = band[1] > band[0] ? 1 : 0;
        const float rms = sqrtf(band[channel] / max(mic_frames, 1u));
        const bool speaking = onset == packet_frames;
        const float threshold = speaking ? max(0.0010f, noise_rms * 1.7f) : max(0.0012f, noise_rms * 3.0f);

        // With speakers, the microphone also hears the game. An adaptive filter learns that path, delay and room
        // included, so the radio cannot pass as speech, which would boost the microphone and duck the clean game audio.
        // It only informs the detector, so 8 kHz is enough.
        constexpr float anti_alias = 0.2304f; // 2 kHz at 48 kHz
        const float step = speaking ? 0.05f : 0.4f; // learn slowly while a voice is in the way
        float echo_power = 0.0f, residual_power = 0.0f;
        uint32_t echo_samples = 0;
        for (uint32_t i = 0; i < frames; ++i)
        {
            const bool last = ++echo_phase == echo_decimation;
            if (last)
            {
                echo_phase = 0;
                echo_position = (echo_position + echo_taps - 1) % echo_taps;
            }
            for (uint32_t c = 0; c < channels; ++c)
            {
                const float v = background[i * channels + c];
                background_bass[c] += detector * (v - background_bass[c]);
                background_low[c][0] += anti_alias * (v - background_bass[c] - background_low[c][0]);
                background_low[c][1] += anti_alias * (background_low[c][0] - background_low[c][1]);
                if (last)
                {
                    // Written twice, so the filter always reads one contiguous window.
                    float* history = echo_history[c];
                    echo_energy -= history[echo_position] * history[echo_position];
                    history[echo_position] = history[echo_position + echo_taps] = background_low[c][1];
                    echo_energy += history[echo_position] * history[echo_position];
                }
            }
            if (i >= mic_frames)
                continue;

            voice_low[0] += anti_alias * (isolated[i * channels + channel] - voice_low[0]);
            voice_low[1] += anti_alias * (voice_low[0] - voice_low[1]);
            if (!last)
                continue;

            float echo = 0.0f;
            for (uint32_t c = 0; c < channels; ++c)
                echo += dot(echo_filter[c], echo_history[c] + echo_position, echo_taps);
            const float residual = voice_low[1] - echo;
            const float correction = step * residual / (static_cast<float>(max(echo_energy, 0.0)) + 0.01f);
            for (uint32_t c = 0; c < channels; ++c)
                add_scaled(echo_filter[c], echo_history[c] + echo_position, correction, echo_taps);
            echo_power += echo * echo;
            residual_power += residual * residual;
            echo_samples++;
        }
        const float echo_rms = sqrtf(echo_power / max(echo_samples, 1u));
        const bool bleeding = echo_rms > 0.0006f;
        // Give the filter a second of audible background to learn before trusting the first phrase.
        if (echo_energy > 0.01)
            echo_learned = min(echo_learned + frames, sample_rate);
        const bool explained = bleeding && (echo_learned < sample_rate || residual_power < (speaking ? 0.35f : 0.6f) * echo_power);
        // Reject rumble and broadband hiss, but allow the higher frequencies
        // in an initial "s" or "sh" to trigger the mix before the first vowel.
        const bool voiced = band[channel] > 0.05f * raw[channel] && difference[channel] < 0.40f * band[channel];
        const bool detected = voiced && rms >= threshold && !explained;
        if (detected)
        {
            // Follow the louder parts of words, not the gaps between syllables.
            const float level = sqrtf(clean[channel] / mic_frames);
            voice_rms = onset ? follow(voice_rms, level, seconds, level > voice_rms ? 0.015f : 0.18f) : level;
            onset = min(packet_frames, onset + mic_frames);
            hold = onset == packet_frames ? sustain : sample_rate * 40 / 1000;
        }
        else
        {
            hold -= min(hold, frames);
            if (!hold || (mic_frames && !speaking))
                onset = 0;
        }

        // Follow quiet gaps quickly and steady background noise slowly, even
        // if a fan triggered the detector at startup. Ignore missing packets.
        if (mic_frames)
            noise_rms = follow(noise_rms, min(rms, 0.006f), seconds, rms < noise_rms ? 0.03f : 0.30f);

        // Aim for -14 dBFS on active words. Don't amplify room noise during
        // long pauses or compensate for a deliberate change of the mic fader.
        const bool active = onset == packet_frames;
        const bool starting = active && !speaking;
        const float voice_db = 20.0f * log10f(max(voice_rms, 1e-6f));
        float adjustment = mix.level_microphone && active ? clamp(-14.0f - voice_db, -15.0f, 32.0f) : 0.0f;
        // Between phrases, turn down a microphone that only hears the speakers. Its delayed, hollow copy would smear the clean game audio.
        if (!active && bleeding)
            adjustment = -24.0f;
        // Catch the start of a phrase quickly. Once speech is established,
        // raise the gain slowly so each soft syllable doesn't cause a surge.
        float response = adjustment < mic_db ? 0.010f : 0.12f;
        if (!active)
            response = 0.075f;
        mic_db = starting ? adjustment : follow(mic_db, adjustment, seconds, response);

        float power = 0.0f;
        for (uint32_t i = 0; i < frames * channels; ++i)
            power += background[i] * background[i];
        power /= frames * channels;
        background_power = follow(background_power, power, seconds, power > background_power ? 0.030f : 0.35f);

        // Compare the actual recorded levels, including both manual trims.
        float target = 0.0f;
        if (active && mix.duck_game_audio && background_power > 0.0f)
        {
            const float background_db = 10.0f * log10f(max(background_power, 1e-10f));
            const float recorded_db = voice_db + mic_db + 20.0f * log10f(mix.microphone_volume);
            target = min(mix.max_reduction_db, max(3.0f, background_db - recorded_db + 12.0f));
        }
        const float ramp = target > reduction_db ? 0.015f : 0.24f;
        reduction_db = starting ? target : follow(reduction_db, target, seconds, mix.duck_game_audio ? ramp : 0.010f);
        return starting;
    }

    AudioCapture::Levels AudioCapture::Read(int16_t* samples, uint32_t frames, const Mix& mix)
    {
        const bool has_background = (m_game && mix.game_volume > 0) || (m_desktop && mix.desktop_volume > 0);
        const bool automatic = m_microphone && mix.microphone_volume > 0 && (mix.level_microphone || (has_background && mix.duck_game_audio));
        // Two full-scale sources can exceed the range even without a voice.
        const bool limited = automatic || m_desktop;
        while (frames)
        {
            const uint32_t count = min(frames, packet_frames);
            const int bytes = static_cast<int>(count * channels * sizeof(float));
            float game[packet_frames * channels] = {}, desktop[packet_frames * channels] = {}, voice[packet_frames * channels] = {};
            if (m_game)
                SDL_GetAudioStreamData(m_game, game, bytes);
            if (m_desktop)
                SDL_GetAudioStreamData(m_desktop, desktop, bytes);
            const int received = m_microphone ? SDL_GetAudioStreamData(m_microphone, voice, bytes) : 0;
            const uint32_t mic_frames = max(received, 0) / (channels * sizeof(float));
            for (uint32_t i = 0; i < count * channels; ++i)
            {
                if (!isfinite(game[i])) game[i] = 0.0f;
                if (!isfinite(desktop[i])) desktop[i] = 0.0f;
                if (!isfinite(voice[i])) voice[i] = 0.0f;
                // Everything that is not the voice shares one level, so music in another app also makes room for speech.
                game[i] = game[i] * mix.game_volume + desktop[i] * mix.desktop_volume;
            }

            // Analyse the full 20 ms encoder packet before mixing its first sample.
            const float mic_start = gain_from_db(m_mix.mic_db);
            const float game_start = gain_from_db(-m_mix.reduction_db);
            const bool starting = automatic && m_mix.Update(game, voice, count, mic_frames, mix);
            if (!automatic)
                m_mix = {};

            const float mic_end = gain_from_db(m_mix.mic_db);
            const float game_end = gain_from_db(-m_mix.reduction_db);

            // Bring the first word forward within 3 ms. Blend later adjustments over the full packet.
            const uint32_t ramp = starting ? min(count, sample_rate * 3 / 1000) : count;
            float peak = 0.0f;
            for (uint32_t i = 0; i < count; ++i)
            {
                const float t = min(1.0f, static_cast<float>(i + 1) / ramp);
                const float mic_gain = mix.microphone_volume * lerp(mic_start, mic_end, t);
                const float game_gain = lerp(game_start, game_end, t);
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
            float limit[packet_frames];
            float gain = 1.0f;
            for (uint32_t i = count; i-- > 0;)
            {
                const float level = max(abs(game[i * channels]), abs(game[i * channels + 1]));
                const float ceiling = limited && level > headroom ? headroom / level : 1.0f;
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
        // Join the capture thread before its stream goes away.
        m_desktop_source.reset();
        if (m_desktop)
        {
            SDL_DestroyAudioStream(m_desktop);
            m_desktop = nullptr;
        }
    }
}
#endif
