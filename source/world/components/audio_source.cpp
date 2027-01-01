/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============
#include "pch.h"
#include "audio_source.h"
#include "camera.h"
#include "volume.h"
#include "terrain.h"
#include "render.h"
#include "../terrain/terrain_acoustics.h"
#include "../entity.h"
#include "../world.h"
#include "../world_systems.h"
#include "../../core/engine.h"
#include "../../audio/audio_reverb.h"
#ifdef _WIN32
#include "../../audio/audio_capture.h"
#endif
#include "../../commands/console/console_commands.h"
#include "../../file_system/file_system.h"
SP_WARNINGS_OFF
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_timer.h>
#define DR_MP3_IMPLEMENTATION
#include <SDL3/dr_mp3.h>
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//==========================

//=== NAMESPACES =============
using namespace std;
using namespace spartan::math;
//============================

namespace
{
    // a head shadows the far ear, it never silences it: at most about 8 db down, with the total power kept
    void pan_gains(float pan, float& left, float& right)
    {
        const float far_ear = 1.0f - 0.6f * min(fabs(pan), 1.0f);
        const float scale   = sqrt(1.0f / (1.0f + far_ear * far_ear));
        left  = scale * (pan > 0.0f ? far_ear : 1.0f);
        right = scale * (pan < 0.0f ? far_ear : 1.0f);
    }
}

#define CHECK_SDL_ERROR(call)           \
if (!(call)) {                          \
    SP_LOG_ERROR("%s", SDL_GetError()); \
    return;                             \
}

namespace audio_clip_cache
{
    struct AudioClip
    {
        uint8_t* buffer     = nullptr;
        uint32_t length     = 0;
        SDL_AudioSpec* spec = nullptr;

        ~AudioClip()
        {
            if (buffer)
            {
                SDL_free(buffer);
                buffer = nullptr;
            }
            delete spec;
            spec = nullptr;
        }
    };
    unordered_map<string, weak_ptr<AudioClip>> cache;
    mutex cache_mutex;

    // a clip keeps the channels it was made with, up to stereo, 3d sources fold them when they play
    shared_ptr<AudioClip> Get(const string& file_path)
    {
        // parallel entity loads can hit this together, the map is not thread safe without a lock
        lock_guard<mutex> lock(cache_mutex);

        auto it = cache.find(file_path);
        if (it != cache.end())
        {
            if (shared_ptr<AudioClip> existing = it->second.lock())
            {
                return existing;
            }
        }

        // decode into an interleaved f32 source buffer, mp3 via dr_mp3, everything else via sdl wav
        SDL_AudioSpec source_spec = {};
        uint8_t* source_buffer    = nullptr;
        uint32_t source_length    = 0;
        const bool is_mp3         = spartan::FileSystem::ConvertToUppercase(spartan::FileSystem::GetExtensionFromFilePath(file_path)) == ".MP3";
        if (is_mp3)
        {
            drmp3_config config      = {};
            drmp3_uint64 frame_count = 0;
            float* pcm               = drmp3_open_file_and_read_pcm_frames_f32(file_path.c_str(), &config, &frame_count, nullptr);
            if (!pcm)
            {
                SP_LOG_ERROR("Failed to decode mp3 '%s'.", file_path.c_str());
                return nullptr;
            }
            source_spec.freq     = static_cast<int>(config.sampleRate);
            source_spec.format   = SDL_AUDIO_F32;
            source_spec.channels = static_cast<int>(config.channels);
            source_buffer        = reinterpret_cast<uint8_t*>(pcm);
            source_length        = static_cast<uint32_t>(frame_count * config.channels * sizeof(float));
        }
        else
        {
            if (!SDL_LoadWAV(file_path.c_str(), &source_spec, &source_buffer, &source_length))
            {
                SP_LOG_ERROR("%s", SDL_GetError());
                return nullptr;
            }
        }

        SDL_AudioSpec target_spec = {};
        target_spec.freq          = source_spec.freq;
        target_spec.format        = SDL_AUDIO_F32;
        target_spec.channels      = min(source_spec.channels, 2);
        uint8_t* target_buffer    = nullptr;
        int target_length         = 0;
        const bool converted      = SDL_ConvertAudioSamples(&source_spec, source_buffer, static_cast<int>(source_length), &target_spec, &target_buffer, &target_length);
        if (is_mp3)
        {
            drmp3_free(source_buffer, nullptr);
        }
        else
        {
            SDL_free(source_buffer);
        }
        if (!converted)
        {
            SP_LOG_ERROR("%s", SDL_GetError());
            return nullptr;
        }

        shared_ptr<AudioClip> clip = make_shared<AudioClip>();
        clip->buffer = target_buffer;
        clip->length = static_cast<uint32_t>(target_length);
        clip->spec   = new SDL_AudioSpec(target_spec);

        cache[file_path] = clip;
        return clip;
    }

    void ReleaseAll()
    {
        lock_guard<mutex> lock(cache_mutex);
        cache.clear();
    }
}

namespace audio_clip_playback
{
    // one playing clip, pulled by the audio thread so a slow frame can never starve it. The source publishes
    // the mix, a stopped voice outlives its source for the few milliseconds it takes to fade
    struct Voice
    {
        ~Voice()
        {
            // unbinding takes the device lock, so no callback is running once this returns
            if (stream)
            {
                SDL_DestroyAudioStream(stream);
            }
        }

        static void SDLCALL Callback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount)
        {
            if (additional_amount > 0)
            {
                static_cast<Voice*>(userdata)->Render(additional_amount);
            }
        }

        // audio thread: no allocation, no locks
        void Render(int bytes_needed)
        {
            // everything rendered last time has been heard by now
            if (drained)
            {
                silent.store(true, memory_order_release);
            }

            const float* samples  = reinterpret_cast<const float*>(clip->buffer);
            const float rate      = static_cast<float>(clip->spec->freq);
            const uint32_t stride = static_cast<uint32_t>(clip->spec->channels);
            const uint32_t frames_total = clip->length / (stride * sizeof(float));
            const uint32_t right  = stride - 1;

            const int64_t jump = seek.exchange(-1, memory_order_acq_rel);
            if (jump >= 0)
            {
                cursor = min(static_cast<uint32_t>(jump), frames_total);
            }

            // a source that stopped ticking (inactive entity, loading screen) holds its place in silence
            const bool leaving    = stopping.load(memory_order_acquire);
            const bool abandoned  = !detached.load(memory_order_acquire) && SDL_GetTicks() - heartbeat.load(memory_order_relaxed) > 500;
            const float gate_goal = leaving || abandoned ? 0.0f : 1.0f;
            const float goal_l    = target_l.load(memory_order_relaxed);
            const float goal_r    = target_r.load(memory_order_relaxed);
            const float goal_fade = target_fade.load(memory_order_relaxed);
            const bool loops      = loop.load(memory_order_relaxed);
            const bool folds      = fold.load(memory_order_relaxed) && stride == 2;
            const bool rings      = reverb_enabled.load(memory_order_acquire);
            const float slew      = 1.0f - expf(-1.0f / (rate * 0.005f));
            const float fade_slew = spartan::audio_region::slew(0.0f, 1.0f, rate, 0.5f);
            const float room      = room_size.load(memory_order_relaxed);
            const float feedback  = decay.load(memory_order_relaxed);
            const float wetness   = wet.load(memory_order_relaxed);
            const spartan::AudioGroup bus = static_cast<spartan::AudioGroup>(group.load(memory_order_relaxed));
            const float muffled   = muffle.load(memory_order_relaxed);
            const float lowpass_a = muffled > 0.0f ? spartan::AudioMixer::GetMuffleCoefficient(muffled, rate) : 1.0f;

            float chunk[chunk_frames * 2];
            float peak = 0.0f;
            int frames_needed = (bytes_needed + static_cast<int>(2 * sizeof(float)) - 1) / static_cast<int>(2 * sizeof(float));
            while (frames_needed > 0)
            {
                const int frames = min(frames_needed, chunk_frames);
                frames_needed   -= frames;

                if (drained || (gate < 1e-4f && gate_goal == 0.0f))
                {
                    fill(chunk, chunk + frames * 2, 0.0f);
                    drained = drained || leaving;
                    SDL_PutAudioStreamData(stream, chunk, frames * 2 * static_cast<int>(sizeof(float)));
                    continue;
                }

                for (int i = 0; i < frames; ++i)
                {
                    if (cursor >= frames_total && loops)
                    {
                        cursor = 0;
                    }

                    float left_sample  = 0.0f;
                    float right_sample = 0.0f;
                    if (cursor < frames_total)
                    {
                        left_sample  = samples[cursor * stride];
                        right_sample = samples[cursor * stride + right];
                        cursor++;
                    }
                    if (folds)
                    {
                        left_sample = right_sample = (left_sample + right_sample) * 0.5f;
                    }

                    gain_l += (goal_l - gain_l) * slew;
                    gain_r += (goal_r - gain_r) * slew;
                    fade   += (goal_fade - fade) * fade_slew;
                    chunk[2 * i]     = left_sample * gain_l * fade;
                    chunk[2 * i + 1] = right_sample * gain_r * fade;
                }

                // the buffers appear with the first published reverb, the flag is what makes them safe to read
                reverb_ready = reverb_ready || rings;
                if (reverb_ready)
                {
                    reverb.Process(chunk, frames, rings, room, feedback, wetness, rate);
                }

                float chunk_peak = 0.0f;
                for (int i = 0; i < frames; ++i)
                {
                    lowpass_l += (chunk[2 * i] - lowpass_l) * lowpass_a;
                    lowpass_r += (chunk[2 * i + 1] - lowpass_r) * lowpass_a;
                    gate      += (gate_goal - gate) * slew;
                    chunk[2 * i]     = lowpass_l * gate;
                    chunk[2 * i + 1] = lowpass_r * gate;
                    chunk_peak = max(chunk_peak, max(fabsf(chunk[2 * i]), fabsf(chunk[2 * i + 1])));
                }
                peak = max(peak, chunk_peak);

                // past its end the clip only has the echo of the space it played in
                if (cursor >= frames_total && !loops)
                {
                    ended.store(true, memory_order_release);
                    quiet_frames = chunk_peak < 1e-4f ? quiet_frames + static_cast<uint32_t>(frames) : 0;
                    drained      = !reverb_ready || !reverb.IsActive() || quiet_frames > spartan::AudioReverb::longest_delay;
                }

                SDL_PutAudioStreamData(stream, chunk, frames * 2 * static_cast<int>(sizeof(float)));
            }

            position.store(cursor, memory_order_relaxed);
            fade_now.store(fade, memory_order_relaxed);
            spartan::AudioMixer::ReportPeak(bus, peak * spartan::AudioMixer::GetGain(bus));
        }

        static constexpr int chunk_frames = 512;

        shared_ptr<audio_clip_cache::AudioClip> clip;
        SDL_AudioStream* stream = nullptr;
        spartan::AudioReverb reverb;

        // main thread
        uint64_t retired_at = 0;

        // published by the main thread
        atomic<float> target_l        { 0.0f };
        atomic<float> target_r        { 0.0f };
        atomic<float> target_fade     { 1.0f }; // slow half second fade of the ambient beds
        atomic<bool> loop             { false };
        atomic<bool> fold             { false }; // both channels into one point in space
        atomic<bool> stopping         { false };
        atomic<bool> detached         { false }; // no source ticks it anymore
        atomic<uint64_t> heartbeat    { 0 };
        atomic<int64_t> seek          { -1 };
        atomic<bool> reverb_enabled   { false };
        atomic<float> room_size       { 0.5f };
        atomic<float> decay           { 0.5f };
        atomic<float> wet             { 0.3f };
        atomic<float> muffle          { 0.0f };
        atomic<uint8_t> group         { 0 };

        // published by the audio thread
        atomic<uint32_t> position     { 0 };
        atomic<float> fade_now        { 1.0f };
        atomic<bool> ended            { false };
        atomic<bool> silent           { false };

        // audio thread
        uint32_t cursor       = 0;
        uint32_t quiet_frames = 0;
        float gain_l          = 0.0f;
        float gain_r          = 0.0f;
        float fade            = 1.0f;
        float gate            = 1.0f;
        float lowpass_l       = 0.0f;
        float lowpass_r       = 0.0f;
        bool reverb_ready     = false;
        bool drained          = false;
    };

    mutex retired_mutex;
    vector<unique_ptr<Voice>> retired;
    atomic<uint32_t> retired_count { 0 };

    // let go of a voice, cut fades it out at once, otherwise its echo rings out
    void retire(unique_ptr<Voice> voice, bool cut)
    {
        voice->stopping.store(cut, memory_order_release);
        voice->detached.store(true, memory_order_release);
        voice->retired_at = SDL_GetTicks();

        lock_guard<mutex> lock(retired_mutex);
        retired.push_back(move(voice));
        retired_count.store(static_cast<uint32_t>(retired.size()), memory_order_relaxed);
    }

    // the time limit covers a device that stopped asking for audio
    void release_silent(bool all = false)
    {
        if (retired_count.load(memory_order_relaxed) == 0)
        {
            return;
        }

        lock_guard<mutex> lock(retired_mutex);
        const uint64_t now = SDL_GetTicks();
        erase_if(retired, [all, now](const unique_ptr<Voice>& voice)
        {
            const uint64_t limit = voice->stopping.load(memory_order_relaxed) ? 1000 : 15000;
            return all || voice->silent.load(memory_order_acquire) || now - voice->retired_at > limit;
        });
        retired_count.store(static_cast<uint32_t>(retired.size()), memory_order_relaxed);
    }
}

namespace audio_device
{
    mutex device_mutex;
    SDL_AudioSpec spec  = {};
    uint32_t id         = 0;
    uint32_t references = 0;

    // sdl clamps the sum to full scale after every stream it adds, before the limiter sees it. Streams go in
    // this quiet and the limiter restores the level, so a busy scene is turned down instead of clipped
    constexpr float headroom = 1.0f / 16.0f;

    // every source sums into one bus, keep the sum under full scale instead of letting it hard clip. The bus runs
    // a moment behind so the gain is already down when a peak arrives, stepping it on the peak itself distorts
    struct Limiter
    {
        static constexpr int frames_max   = 512;
        static constexpr int channels_max = 8;
        float delay[frames_max * channels_max];
        float needed[frames_max];
        float smoothed[frames_max];
        float lowest;
        float envelope;
        double sum;
        int window;
        int channels;
        int position;

        void Reset(int new_window, int new_channels)
        {
            window   = new_window;
            channels = new_channels;
            position = 0;
            lowest   = envelope = 1.0f;
            sum      = static_cast<double>(window);
            fill(begin(delay), end(delay), 0.0f);
            fill(begin(needed), end(needed), 1.0f);
            fill(begin(smoothed), end(smoothed), 1.0f);
        }
    };
    Limiter limiter; // audio thread

    void SDLCALL master_limiter(void* userdata, const SDL_AudioSpec* mix_spec, float* buffer, int buffer_bytes)
    {
        const int channels  = clamp(mix_spec->channels, 1, Limiter::channels_max);
        const int rate      = max(mix_spec->freq, 8000);
        const int frames    = buffer_bytes / static_cast<int>(sizeof(float) * channels);
        const int window    = clamp(rate * 3 / 2000, 16, Limiter::frames_max); // 1.5 ms
        const float ceiling = 0.97f;
        const float release = 1.0f - expf(-1.0f / (0.15f * static_cast<float>(rate)));
        if (limiter.window != window || limiter.channels != channels)
        {
            limiter.Reset(window, channels);
        }

        for (int frame = 0; frame < frames; frame++)
        {
            float* samples = buffer + frame * channels;
            float* held    = limiter.delay + limiter.position * channels;
            float peak     = 0.0f;
            for (int c = 0; c < channels; c++)
            {
                // one bad sample from a synthesizer must not stay in the running sum
                held[c] = isfinite(samples[c]) ? samples[c] / headroom : 0.0f;
                peak    = max(peak, fabsf(held[c]));
            }

            // the lowest gain any frame in the window asks for
            const float need    = peak > ceiling ? ceiling / peak : 1.0f;
            const float leaving = limiter.needed[limiter.position];
            limiter.needed[limiter.position] = need;
            if (need <= limiter.lowest)
            {
                limiter.lowest = need;
            }
            else if (leaving <= limiter.lowest)
            {
                limiter.lowest = *min_element(limiter.needed, limiter.needed + window);
            }

            // down at once, back up slowly so the gain riding is inaudible, then averaged into a ramp
            limiter.envelope = limiter.lowest < limiter.envelope ? limiter.lowest : limiter.envelope + (limiter.lowest - limiter.envelope) * release;
            limiter.sum     += limiter.envelope - limiter.smoothed[limiter.position];
            limiter.smoothed[limiter.position] = limiter.envelope;

            const float gain = min(static_cast<float>(limiter.sum / window), 1.0f);
            limiter.position = (limiter.position + 1) % window;
            held             = limiter.delay + limiter.position * channels;
            for (int c = 0; c < channels; c++)
            {
                samples[c] = held[c] * gain;
            }
        }

#ifdef _WIN32
        spartan::AudioCapture::SubmitGameAudio(*mix_spec, buffer, buffer_bytes);
#endif
    }

    // acquire the shared audio device, open it if it's not already open
    void acquire()
    {
        // every source counts, also when the device failed to open, since every source releases
        lock_guard<mutex> lock(device_mutex);
        ++references;
        if (id == 0)
        {
            id = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
            if (id == 0)
            {
                SP_LOG_ERROR("%s", SDL_GetError());
                return;
            }
            if (!SDL_GetAudioDeviceFormat(id, &spec, nullptr))
            {
                SP_LOG_ERROR("%s", SDL_GetError());
            }
            limiter.window = 0; // the first block sizes it
            if (!SDL_SetAudioPostmixCallback(id, master_limiter, nullptr))
            {
                SP_LOG_ERROR("%s", SDL_GetError());
            }
        }
    }

    int sample_rate()
    {
        lock_guard<mutex> lock(device_mutex);
        return spec.freq > 0 ? spec.freq : 48000;
    }

    // release the shared audio device, close it when no one is using it
    void release()
    {
        lock_guard<mutex> lock(device_mutex);
        --references;
        if (references == 0 && id != 0)
        {
            audio_clip_playback::release_silent(true);
            SDL_CloseAudioDevice(id);
            id = 0;
        }
    }
}

namespace spartan
{
    namespace
    {
        TConsoleVar<float> ambience_volume("audio.ambience_volume", 1.0f, "soundscape master volume, 0 to 1; leaves vehicles and other audio unchanged");

        // Synthesizers outlive the pause and would hold their last note, so photo mode silences the world.
        // Flat sfx and music stay, they are the interface.
        bool is_silenced(const AudioSource& source)
        {
            if (source.GetMute()) return true;
            if (!world_systems::GetConfig().photo.open) return false;
            const AudioGroup group = source.GetResolvedGroup();
            return source.GetIs3d() || group == AudioGroup::Vehicle || group == AudioGroup::Ambience;
        }
    }
    AudioSource::AudioSource(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_GET_SET(GetAudioClipName, SetAudioClip, std::string);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_is_3d, SetIs3d, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_mute, SetMute, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_loop, SetLoop, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_play_on_start, SetPlayOnStart, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_volume, SetVolume, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_pitch, SetPitch, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_reverb_enabled, SetReverbEnabled, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_reverb_room_size, SetReverbRoomSize, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_reverb_decay, SetReverbDecay, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_reverb_wet, SetReverbWet, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetAmbient, SetAmbient, bool);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetAmbientProfile, SetAmbientProfile, uint32_t);

        audio_device::acquire();
    }

    AudioSource::~AudioSource()
    {
        StopClip();

        if (m_stream)
        {
            SDL_DestroyAudioStream(m_stream);
            m_stream = nullptr;
        }

        audio_device::release();
    }

    void AudioSource::Initialize()
    {
        Component::Initialize();
    }

    void AudioSource::Start()
    {
        if (m_play_on_start && !m_ambient)
        {
            PlayClip();
            m_auto_play_consumed = true;
        }
    }

    void AudioSource::Stop()
    {
        StopClip();
        m_auto_play_consumed = false;
        m_ambient_gain = m_ambient_target = m_ambient_update_timer = 0.0f;
    }

    void AudioSource::Remove()
    {
        StopClip();
    }

    void AudioSource::UpdateSpatial()
    {
        Camera* camera = m_is_3d ? World::GetCamera() : nullptr;
        if (!camera)
        {
            return;
        }

        const Vector3 camera_position = camera->GetEntity()->GetPosition();
        const Vector3 sound_position  = GetEntity()->GetPosition();
        const Vector3 camera_to_sound = sound_position - camera_position;
        const float distance          = camera_to_sound.Length();

        // panning, a source as big as a car surrounds a listener sitting in it or standing beside it,
        // so it only takes a direction a few meters out
        const float directional = clamp((distance - 0.5f) / 2.5f, 0.0f, 1.0f);
        m_pan                   = distance > 1e-4f ? Vector3::Dot(camera_to_sound / distance, camera->GetEntity()->GetRight()) * directional : 0.0f;

        // attenuation
        const float rolloff_factor = 15.0f;
        m_attenuation              = 1.0f / (1.0f + (distance * distance) / (rolloff_factor * rolloff_factor));

        // doppler effect, a source that was not playing last frame has no motion to compare with
        const float dt = static_cast<float>(Timer::GetDeltaTimeRealSec());
        if (m_has_previous && dt > 1e-5f && distance > 1e-4f)
        {
            const float speed_of_sound = 343.0f;
            const Vector3 rel_velocity = ((camera_position - m_camera_position_previous) - (sound_position - m_position_previous)) / dt;
            float approach_speed       = Vector3::Dot(camera_to_sound / distance, rel_velocity);

            // nothing on the island moves this fast or gains this much speed in a frame, it is a camera cut or a teleport
            const bool is_cut         = fabs(approach_speed) > 200.0f || fabs(approach_speed - m_approach_speed_previous) > 60.0f;
            m_approach_speed_previous = approach_speed;
            if (is_cut)
            {
                approach_speed = (m_doppler_ratio - 1.0f) * speed_of_sound;
            }
            m_doppler_ratio = lerp(m_doppler_ratio, 1.0f + approach_speed / speed_of_sound, 1.0f - expf(-dt / 0.075f));
            SetPitch(m_pitch);
        }
        m_camera_position_previous = camera_position;
        m_position_previous        = sound_position;
        m_has_previous             = true;
    }

    void AudioSource::SetIs3d(const bool is_3d)
    {
        if (m_is_3d == is_3d)
        {
            return;
        }

        m_is_3d         = is_3d;
        m_pan           = 0.0f;
        m_attenuation   = 1.0f;
        m_doppler_ratio = 1.0f;
        m_has_previous  = false;
        SetPitch(m_pitch);
    }

    void AudioSource::Tick()
    {
        audio_clip_playback::release_silent();

        const bool in_play_mode = Engine::IsPlayingUnpaused();
        if (m_ambient)
        {
            TickAmbient(in_play_mode);
            return;
        }

        // auto start playback when entering play mode, covers cases where Start was missed
        // due to async world load timing or entities arriving after the play transition
        if (in_play_mode && m_play_on_start && !m_is_playing && !m_auto_play_consumed && !m_synthesis_mode && m_clip)
        {
            PlayClip();
            m_auto_play_consumed = true;
        }

        // a stopped synthesis stream keeps playing its fade, release it once the audio thread reports silence
        if (!m_is_playing && m_synthesis_mode && m_stream && m_synthesis_state.load(memory_order_acquire) == synthesis_silent)
        {
            DestroyStream();
        }

        // the clip has run out, what is left of its echo plays on without the source
        if (m_voice && m_voice->ended.load(memory_order_acquire))
        {
            audio_clip_playback::retire(move(m_voice), false);
            m_is_playing = false;
        }

        if (!m_is_playing)
        {
            m_has_previous = false;
            return;
        }

        UpdateSpatial();

        // check if inside any volume that has reverb enabled
        {
            Vector3 source_position      = GetEntity()->GetPosition();
            bool found_reverb_volume     = false;

            for (Entity* entity : World::GetEntitiesWithVolume())
            {
                Volume* volume = entity->GetComponent<Volume>();
                if (!volume || !volume->GetReverbEnabled())
                {
                    continue;
                }

                // transform the volume's local bounding box into world space
                BoundingBox transformed_box = volume->GetBoundingBox() * entity->GetMatrix();
                if (transformed_box.Contains(source_position))
                {
                    // derive reverb parameters from the volume's physical size
                    // larger volumes produce longer, more resonant reverb
                    Vector3 size       = transformed_box.GetSize();
                    float longest_axis = max({ size.x, size.y, size.z });
                    float size_factor  = clamp(longest_axis / 50.0f, 0.0f, 1.0f); // 50m+ = full scale

                    m_reverb_enabled   = true;
                    m_reverb_room_size = 0.6f + size_factor * 0.4f;               // [0.6, 1.0]
                    m_reverb_decay     = 0.7f + size_factor * 0.28f;              // [0.7, 0.98]
                    m_reverb_wet       = 0.6f + size_factor * 0.35f;              // [0.6, 0.95]
                    found_reverb_volume = true;
                    break;
                }
            }

            // leaving a reverb volume, disable the override
            if (!found_reverb_volume && m_volume_reverb_active)
            {
                m_reverb_enabled = false;
            }

            m_volume_reverb_active = found_reverb_volume;
        }

        ApplyMixer();

        // the audio thread pulls the sound itself, it only needs the mix
        if (m_synthesis_mode)
        {
            PublishSynthesisMix();
        }
        else
        {
            PublishClipMix();
        }
    }

    void AudioSource::SetSynthesisMode(bool enabled, SynthesisCallback callback)
    {
        // the audio thread calls the callback, so it can only be swapped once no stream pulls it
        if (m_stream)
        {
            DestroyStream();
        }
        m_is_playing = false;

        m_synthesis_mode     = enabled;
        m_synthesis_callback = callback;
    }

    int AudioSource::GetDeviceSampleRate()
    {
        return audio_device::sample_rate();
    }

    void AudioSource::StartSynthesis()
    {
        if (m_is_playing) return;
        if (!m_synthesis_mode || !m_synthesis_callback)
        {
            SP_LOG_ERROR("synthesis mode not enabled or no callback set");
            return;
        }

        // restarted inside its own fade: take the stream back unless it already went silent
        if (m_stream)
        {
            int expected = synthesis_stopping;
            if (m_synthesis_state.compare_exchange_strong(expected, synthesis_running, memory_order_acq_rel))
            {
                m_is_playing = true;
                PublishSynthesisMix();
                return;
            }
            DestroyStream();
        }

        // the synthesizers render at the device rate, so sdl only converts the format
        m_synthesis_rate = audio_device::sample_rate();
        SDL_AudioSpec src_spec = {};
        src_spec.freq          = m_synthesis_rate;
        src_spec.format        = SDL_AUDIO_F32;
        src_spec.channels      = 2;
        m_stream = SDL_CreateAudioStream(&src_spec, &audio_device::spec);
        m_mixer_gain = -1.0f;
        if (!m_stream)
        {
            SP_LOG_ERROR("%s", SDL_GetError());
            return;
        }

        // everything the audio thread touches is allocated here, before it can run
        if (!m_reverb)
        {
            m_reverb = make_unique<AudioReverb>();
        }
        m_reverb->Allocate();
        m_synthesis_chunk.assign(synthesis_chunk_frames * 2, 0.0f);
        m_synthesis_gain_l = m_synthesis_gain_r = 0.0f;
        m_synthesis_state.store(synthesis_running, memory_order_release);
        m_is_playing = true;
        ApplyMixer();
        PublishSynthesisMix();

        CHECK_SDL_ERROR(SDL_SetAudioStreamGetCallback(m_stream, &AudioSource::SynthesisStreamCallback, this));
        CHECK_SDL_ERROR(SDL_BindAudioStream(audio_device::id, m_stream));
        SetPitch(m_pitch);
        CHECK_SDL_ERROR(SDL_ResumeAudioStreamDevice(m_stream));
    }

    void AudioSource::StopSynthesis()
    {
        if (!m_is_playing)
        {
            return;
        }

        // cutting mid waveform clicks, the audio thread fades to silence and Tick releases the stream
        m_is_playing = false;
        if (m_stream)
        {
            m_synthesis_state.store(synthesis_stopping, memory_order_release);
        }
    }

    void AudioSource::DestroyStream()
    {
        if (!m_stream)
        {
            return;
        }

        // unbinding takes the device lock, so no callback is running once this returns
        SDL_ClearAudioStream(m_stream);
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
        m_synthesis_state.store(synthesis_running, memory_order_release);
    }

    void AudioSource::PublishSynthesisMix()
    {
        const float gain = is_silenced(*this) ? 0.0f : m_volume * m_attenuation;
        float left_factor  = 0.0f;
        float right_factor = 0.0f;
        pan_gains(m_pan, left_factor, right_factor);
        m_synthesis_target_l.store(gain * left_factor, memory_order_relaxed);
        m_synthesis_target_r.store(gain * right_factor, memory_order_relaxed);
        m_synthesis_room_size.store(m_reverb_room_size, memory_order_relaxed);
        m_synthesis_decay.store(m_reverb_decay, memory_order_relaxed);
        m_synthesis_wet.store(m_reverb_wet, memory_order_relaxed);
        m_synthesis_reverb.store(m_reverb_enabled, memory_order_relaxed);
    }

    void AudioSource::SynthesisStreamCallback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount)
    {
        if (additional_amount > 0)
        {
            static_cast<AudioSource*>(userdata)->RenderSynthesis(stream, additional_amount);
        }
    }

    void AudioSource::RenderSynthesis(SDL_AudioStream* stream, int bytes_needed)
    {
        // audio thread: no allocation, no locks, only the atomics published by the main thread
        const int state       = m_synthesis_state.load(memory_order_acquire);
        const bool stopping   = state != synthesis_running;
        const float target_l  = stopping ? 0.0f : m_synthesis_target_l.load(memory_order_relaxed);
        const float target_r  = stopping ? 0.0f : m_synthesis_target_r.load(memory_order_relaxed);
        const bool reverb     = m_synthesis_reverb.load(memory_order_relaxed);
        const float rate      = static_cast<float>(m_synthesis_rate);
        // 5 ms slew hides frame-rate volume and pan steps, the stop fade reaches -80 db in about 40 ms
        const float slew      = 1.0f - expf(-1.0f / (rate * (stopping ? 0.0045f : 0.005f)));

        const float room_size = m_synthesis_room_size.load(memory_order_relaxed);
        const float decay     = m_synthesis_decay.load(memory_order_relaxed);
        const float wet       = m_synthesis_wet.load(memory_order_relaxed);

        int frames_needed = (bytes_needed + static_cast<int>(2 * sizeof(float)) - 1) / static_cast<int>(2 * sizeof(float));
        float peak = 0.0f;
        float meter_peak       = 0.0f;
        const AudioGroup group = static_cast<AudioGroup>(m_synthesis_group.load(memory_order_relaxed));
        const float muffle     = m_synthesis_muffle.load(memory_order_relaxed);
        const float lowpass_a  = muffle > 0.0f ? AudioMixer::GetMuffleCoefficient(muffle, rate) : 1.0f;
        while (frames_needed > 0)
        {
            const int frames = min(frames_needed, static_cast<int>(synthesis_chunk_frames));
            frames_needed -= frames;
            float* chunk = m_synthesis_chunk.data();

            if (state == synthesis_silent)
            {
                fill(chunk, chunk + frames * 2, 0.0f);
            }
            else
            {
                // once faded, stop pulling the shared synthesizer so the next car's stream owns it alone
                if (stopping && max(m_synthesis_gain_l, m_synthesis_gain_r) < 1e-4f)
                {
                    fill(chunk, chunk + frames * 2, 0.0f);
                }
                else
                {
                    m_synthesis_callback(chunk, frames);
                    for (int i = 0; i < frames; ++i)
                    {
                        m_synthesis_gain_l += (target_l - m_synthesis_gain_l) * slew;
                        m_synthesis_gain_r += (target_r - m_synthesis_gain_r) * slew;
                        chunk[2 * i]     *= m_synthesis_gain_l;
                        chunk[2 * i + 1] *= m_synthesis_gain_r;
                    }
                }

                m_reverb->Process(chunk, frames, reverb, room_size, decay, wet, rate);

                for (int i = 0; i < frames; ++i)
                {
                    m_synthesis_lowpass_l += (chunk[2 * i] - m_synthesis_lowpass_l) * lowpass_a;
                    m_synthesis_lowpass_r += (chunk[2 * i + 1] - m_synthesis_lowpass_r) * lowpass_a;
                    chunk[2 * i]     = m_synthesis_lowpass_l;
                    chunk[2 * i + 1] = m_synthesis_lowpass_r;
                    meter_peak = max(meter_peak, max(fabsf(m_synthesis_lowpass_l), fabsf(m_synthesis_lowpass_r)));
                }

                if (stopping)
                {
                    for (int i = 0; i < frames * 2; ++i)
                    {
                        peak = max(peak, fabsf(chunk[i]));
                    }
                }
            }

            SDL_PutAudioStreamData(stream, chunk, frames * 2 * static_cast<int>(sizeof(float)));
        }
        AudioMixer::ReportPeak(group, meter_peak * AudioMixer::GetGain(group));

        // report silence once the fade and any reverb tail are done; a restart that raced us wins
        if (state == synthesis_stopping && max(m_synthesis_gain_l, m_synthesis_gain_r) < 1e-4f && peak < 1e-4f)
        {
            int expected = synthesis_stopping;
            m_synthesis_state.compare_exchange_strong(expected, synthesis_silent, memory_order_acq_rel);
        }
    }

    void AudioSource::SetAmbient(bool value)
    {
        if (m_ambient == value) return;
        StopClip();
        m_ambient = value;
        m_ambient_gain = m_ambient_target = m_ambient_update_timer = 0.0f;
    }

    void AudioSource::TickAmbient(bool in_play_mode)
    {
        // Never pause the shared SDL device: the car and other sounds use it too.
        if (!in_play_mode || !m_play_on_start || !m_clip || !GetEntity()->GetActive())
        {
            StopClip();
            m_ambient_gain = m_ambient_target = m_ambient_update_timer = 0.0f;
            return;
        }

        m_ambient_update_timer -= static_cast<float>(Timer::GetDeltaTimeRealSec());
        if (m_ambient_update_timer <= 0.0f)
        {
            m_ambient_update_timer = 0.1f;
            Volume* region = GetEntity()->GetComponent<Volume>();
            Camera* camera = World::GetCamera();
            m_ambient_target = region && camera && !m_mute ? region->GetAudioWeight(camera->GetEntity()->GetPosition()) : 0.0f;
            if (m_ambient_target > 0.0f)
            {
                const Vector3 listener = camera->GetEntity()->GetPosition();
                // All ambient sources share one 10 Hz environmental query. The
                // existing instance spatial groups track placement, carving and
                // transforms; neither frustum visibility nor LOD affects sound.
                static double sampled_at = -1.0;
                static Vector3 sampled_position = Vector3::Infinity;
                static unordered_map<string, float> group_weights;
                static bool indoors = false;
                static float canopy = 0.0f, scrub = 0.0f, exposure = 1.0f;
                const double now = Timer::GetTimeSec();
                if (now - sampled_at >= 0.1 || Vector3::DistanceSquared(sampled_position, listener) > 25.0f)
                {
                    sampled_at = now;
                    sampled_position = listener;
                    group_weights.clear();
                    indoors = false;
                    canopy = scrub = 0.0f;
                    exposure = 1.0f;
                    for (Entity* entity : World::GetAmbientCandidates())
                    {
                        if (!entity->GetActive()) continue;
                        if (Volume* other = entity->GetComponent<Volume>())
                        {
                            if (other->GetReverbEnabled() && (other->GetBoundingBox() * entity->GetMatrix()).Contains(listener)) indoors = true;
                            AudioSource* source = entity->GetComponent<AudioSource>();
                            if (source && source->m_ambient && source->m_play_on_start && !source->m_mute && source->m_clip)
                                group_weights[other->GetAudioGroup()] += other->GetAudioWeight(listener);
                        }
                        if (Terrain* terrain = entity->GetComponent<Terrain>())
                        {
                            TerrainSurfaceSample surface;
                            if (terrain->SampleSurface(listener.x, listener.z, surface))
                                exposure = clamp(surface.occlusion * 0.7f + surface.insolation * 0.3f, 0.0f, 1.0f);
                        }
                        const bool tree = entity->HasTag("terrain_canopy");
                        const bool bush = entity->HasTag("terrain_scrub");
                        if (!tree && !bush) continue;
                        Render* render = entity->GetComponent<Render>();
                        // An emptied scatter renderer is not a plant at its tile origin.
                        if (!render || !render->HasInstancing()) continue;
                        render->UpdateAabb();
                        const float radius = tree ? 70.0f : 35.0f;
                        if (Vector3::DistanceSquared(listener, render->GetBoundingBox().GetClosestPoint(listener)) >= radius * radius) continue;
                        for (const Render::InstanceBoundsGroup& group : render->GetInstanceBoundsGroups())
                        {
                            if (Vector3::DistanceSquared(listener, group.bounds.GetClosestPoint(listener)) >= radius * radius) continue;
                            for (uint32_t j = 0; j < group.count; ++j)
                            {
                                const BoundingBox& bounds = render->GetInstanceBounds(render->GetGroupedInstanceIndex(group.offset + j));
                                const Vector3 size = bounds.GetSize();
                                const float distance = (listener - bounds.GetClosestPoint(listener)).Length();
                                const float area = terrain_acoustics::contribution(distance, size.x, size.z, radius);
                                (tree ? canopy : scrub) += area;
                            }
                        }
                    }
                    canopy = clamp(canopy / 600.0f, 0.0f, 1.0f);
                    scrub = clamp(scrub / 160.0f, 0.0f, 1.0f);
                }
                // Overlap does not raise the overall level. Isolated outer edges still fade to silence.
                const float total = region->GetAudioGroup().empty() ? 0.0f : group_weights[region->GetAudioGroup()];
                m_ambient_target /= std::max(1.0f, total);
                m_habitat_gain = terrain_acoustics::gain(m_ambient_profile, canopy, scrub, exposure);
                m_ambient_target *= m_habitat_gain;
                if (indoors) m_ambient_target *= 0.2f;
                const float master = ambience_volume.GetValue();
                m_ambient_target *= std::isfinite(master) ? std::clamp(master, 0.0f, 1.0f) : 0.0f;
            }
        }

        if (m_ambient_target <= 0.0001f && m_ambient_gain <= 0.0001f)
        {
            StopClip(); // distant regions have decoded shared clips, but no active streams or mixing work
            m_ambient_gain = 0.0f;
            return;
        }
        if (!m_is_playing)
        {
            PlayClip();
        }
        if (m_voice)
        {
            ApplyMixer();
            PublishClipMix();
            m_ambient_gain = m_voice->fade_now.load(memory_order_relaxed);
        }
    }

    AudioGroup AudioSource::GetResolvedGroup() const
    {
        if (m_group != AudioGroup::Auto)
        {
            return m_group;
        }
        return m_ambient ? AudioGroup::Ambience : AudioGroup::Sfx;
    }

    void AudioSource::SetGroup(AudioGroup group)
    {
        m_group = group < AudioGroup::Count ? group : AudioGroup::Auto;
    }

    void AudioSource::ApplyMixer()
    {
        const AudioGroup group = GetResolvedGroup();
        m_synthesis_group.store(static_cast<uint8_t>(group), memory_order_relaxed);
        m_synthesis_muffle.store(AudioMixer::GetMuffle(group), memory_order_relaxed);
        SDL_AudioStream* stream = m_voice ? m_voice->stream : m_stream;
        if (!stream)
        {
            return;
        }

        // the stream gain is applied at mix time, so a fader move is heard without waiting for queued audio
        const float gain = AudioMixer::GetGain(group) * audio_device::headroom;
        if (gain != m_mixer_gain && SDL_SetAudioStreamGain(stream, gain))
            m_mixer_gain = gain;
        const float pitch = AudioMixer::GetPitch(group);
        if (pitch != m_mixer_pitch)
        {
            m_mixer_pitch = pitch;
            SetPitch(m_pitch);
        }
    }

    float AudioSource::GetPlaybackPosition() const
    {
        return GetProgress() * GetDuration();
    }

    void AudioSource::SetPlaybackPosition(float seconds)
    {
        if (!m_voice)
        {
            return;
        }
        const float clamped = isfinite(seconds) ? clamp(seconds, 0.0f, GetDuration()) : 0.0f;
        const uint32_t frame = static_cast<uint32_t>(clamped * static_cast<float>(m_clip->spec->freq));
        m_voice->position.store(frame, memory_order_relaxed);
        m_voice->seek.store(frame, memory_order_release);
    }

    void AudioSource::Save(pugi::xml_node& node)
    {
        node.append_attribute("path")              = m_file_path.c_str();
        node.append_attribute("is_3d")             = m_is_3d;
        node.append_attribute("mute")              = m_mute;
        node.append_attribute("loop")              = m_loop;
        node.append_attribute("play_on_start")     = m_play_on_start;
        node.append_attribute("volume")            = m_volume;
        node.append_attribute("pitch")             = m_pitch;
        node.append_attribute("reverb_enabled")    = m_reverb_enabled;
        node.append_attribute("reverb_room_size")  = m_reverb_room_size;
        node.append_attribute("reverb_decay")      = m_reverb_decay;
        node.append_attribute("reverb_wet")        = m_reverb_wet;
        node.append_attribute("ambient")           = m_ambient;
        node.append_attribute("ambient_profile")   = m_ambient_profile;
        node.append_attribute("group")             = static_cast<uint32_t>(m_group);
    }

    void AudioSource::Load(pugi::xml_node& node)
    {
        m_file_path        = node.attribute("path").as_string("N/A");
        m_is_3d            = node.attribute("is_3d").as_bool(false);
        m_mute             = node.attribute("mute").as_bool(false);
        m_loop             = node.attribute("loop").as_bool(true);
        m_play_on_start    = node.attribute("play_on_start").as_bool(true);
        m_volume           = node.attribute("volume").as_float(1.0f);
        m_pitch            = node.attribute("pitch").as_float(1.0f);
        m_reverb_enabled   = node.attribute("reverb_enabled").as_bool(false);
        m_reverb_room_size = node.attribute("reverb_room_size").as_float(0.5f);
        m_reverb_decay     = node.attribute("reverb_decay").as_float(0.5f);
        m_reverb_wet       = node.attribute("reverb_wet").as_float(0.3f);
        m_ambient          = node.attribute("ambient").as_bool(false);
        SetAmbientProfile(node.attribute("ambient_profile").as_uint(0));
        SetGroup(static_cast<AudioGroup>(node.attribute("group").as_uint(0)));

        SetAudioClip(m_file_path);
    }

    AudioSource::ClipHandle AudioSource::PreloadAudioClip(const string& file_path)
    {
        return { audio_clip_cache::Get(file_path) };
    }

    void AudioSource::SetAudioClip(const string& file_path)
    {
        const bool was_playing = m_is_playing;
        StopClip();
        // store the filename from the provided path
        m_file_path = file_path;
        m_name      = FileSystem::GetFileNameFromFilePath(file_path);
        m_clip      = audio_clip_cache::Get(file_path);
        if (!m_clip)
        {
            SP_LOG_ERROR("Failed to load audio clip: %s", file_path.c_str());
        }
        else if (was_playing)
        {
            if (m_ambient) m_ambient_gain = 0.0f;
            PlayClip();
        }
    }

    void AudioSource::PlayClip()
    {
        if (m_is_playing) return;
        if (!m_clip || m_clip->length == 0)
        {
            SP_LOG_ERROR("No valid audio clip set");
            return;
        }

        audio_clip_playback::release_silent();

        // source is stereo float32, destination is device spec
        auto voice             = make_unique<audio_clip_playback::Voice>();
        SDL_AudioSpec src_spec = {};
        src_spec.freq          = m_clip->spec->freq;
        src_spec.format        = SDL_AUDIO_F32;
        src_spec.channels      = 2;
        voice->clip            = m_clip;
        voice->stream          = SDL_CreateAudioStream(&src_spec, &audio_device::spec);
        if (!voice->stream)
        {
            SP_LOG_ERROR("%s", SDL_GetError());
            return;
        }

        // Regional recordings are staggered so overlapping copies do not reinforce one another, and
        // carry on as if they had played all along.
        if (m_ambient)
        {
            const uint32_t frames = m_clip->length / static_cast<uint32_t>(m_clip->spec->channels * sizeof(float));
            const auto elapsed    = static_cast<uint64_t>(Timer::GetTimeSec() * m_clip->spec->freq);
            voice->cursor         = frames ? static_cast<uint32_t>((elapsed + GetEntity()->GetObjectId()) % frames) : 0;
            voice->fade           = 0.0f;
            voice->fade_now.store(0.0f, memory_order_relaxed);
            voice->position.store(voice->cursor, memory_order_relaxed);
        }

        m_voice      = move(voice);
        m_is_playing = true;
        m_mixer_gain = -1.0f;

        // the first sample already has its place, volume and pitch
        m_has_previous  = false;
        m_doppler_ratio = 1.0f;
        UpdateSpatial();
        ApplyMixer();
        SetPitch(m_pitch);
        PublishClipMix();
        m_voice->gain_l = m_voice->target_l.load(memory_order_relaxed);
        m_voice->gain_r = m_voice->target_r.load(memory_order_relaxed);

        if (!SDL_SetAudioStreamGetCallback(m_voice->stream, &audio_clip_playback::Voice::Callback, m_voice.get()) || !SDL_BindAudioStream(audio_device::id, m_voice->stream))
        {
            SP_LOG_ERROR("%s", SDL_GetError());
            m_voice.reset();
            m_is_playing = false;
        }
    }

    void AudioSource::StopClip()
    {
        // cutting mid waveform clicks, the voice fades by itself in a few milliseconds
        if (m_voice)
        {
            audio_clip_playback::retire(move(m_voice), true);
        }

        // a synthesis stream can still be fading after its source stopped playing, release it too
        DestroyStream();
        m_is_playing = false;
    }

    float AudioSource::GetProgress() const
    {
        if (!m_voice)
        {
            return 0.0f;
        }

        const uint32_t frames = m_clip->length / static_cast<uint32_t>(m_clip->spec->channels * sizeof(float));
        return frames ? static_cast<float>(m_voice->position.load(memory_order_relaxed)) / static_cast<float>(frames) : 0.0f;
    }

    float AudioSource::GetDuration() const
    {
        if (!m_clip || !m_clip->spec || m_clip->length == 0 || m_clip->spec->freq <= 0 || m_clip->spec->channels <= 0)
        {
            return 0.0f;
        }

        return static_cast<float>(m_clip->length) / static_cast<float>(m_clip->spec->channels * sizeof(float) * m_clip->spec->freq);
    }

    void AudioSource::SetMute(bool mute)
    {
        if (m_mute == mute)
        {
            return;
        }

        m_mute = mute;
    }

    void AudioSource::SetVolume(float volume)
    {
        m_volume = clamp(volume, 0.0f, 1.0f);
    }

    void AudioSource::SetPitch(const float pitch)
    {
        m_pitch = clamp(pitch, 0.01f, 5.0f);

        SDL_AudioStream* stream = m_voice ? m_voice->stream : m_stream;
        if (m_is_playing && stream)
        {
            const float effective_pitch = clamp(m_pitch * m_doppler_ratio * m_mixer_pitch, 0.01f, 10.0f);
            CHECK_SDL_ERROR(SDL_SetAudioStreamFrequencyRatio(stream, effective_pitch));
        }
    }

    void AudioSource::SetReverbRoomSize(const float room_size)
    {
        m_reverb_room_size = clamp(room_size, 0.0f, 1.0f);
    }

    void AudioSource::SetReverbDecay(const float decay)
    {
        m_reverb_decay = clamp(decay, 0.0f, 0.99f); // cap at 0.99 to prevent infinite buildup
    }

    void AudioSource::SetReverbWet(const float wet)
    {
        m_reverb_wet = clamp(wet, 0.0f, 1.0f);
    }

    void AudioSource::PublishClipMix()
    {
        if (!m_voice)
        {
            return;
        }

        // an ambient bed is not a point in space, its region decides how loud it is
        float left_factor  = 1.0f;
        float right_factor = 1.0f;
        if (!m_ambient)
        {
            pan_gains(m_pan, left_factor, right_factor);
        }
        const float gain = is_silenced(*this) ? 0.0f : m_volume * m_attenuation;
        m_voice->target_l.store(gain * left_factor, memory_order_relaxed);
        m_voice->target_r.store(gain * right_factor, memory_order_relaxed);
        m_voice->target_fade.store(m_ambient ? m_ambient_target : 1.0f, memory_order_relaxed);
        m_voice->loop.store(m_loop, memory_order_relaxed);
        m_voice->fold.store(m_is_3d && !m_ambient, memory_order_relaxed);

        const AudioGroup group = GetResolvedGroup();
        m_voice->group.store(static_cast<uint8_t>(group), memory_order_relaxed);
        m_voice->muffle.store(AudioMixer::GetMuffle(group), memory_order_relaxed);

        const bool reverb = m_reverb_enabled && !m_ambient;
        if (reverb && !m_voice->reverb.IsAllocated())
        {
            m_voice->reverb.Allocate();
        }
        m_voice->room_size.store(m_reverb_room_size, memory_order_relaxed);
        m_voice->decay.store(m_reverb_decay, memory_order_relaxed);
        m_voice->wet.store(m_reverb_wet, memory_order_relaxed);
        m_voice->reverb_enabled.store(reverb, memory_order_release);
        m_voice->heartbeat.store(SDL_GetTicks(), memory_order_relaxed);
    }
}
