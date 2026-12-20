/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= includes =========
#include "component.h"
#include "../../audio/audio_mixer.h"
#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include <functional>
//====================

struct SDL_AudioStream;
struct SDL_AudioSpec;
namespace audio_clip_cache
{
    struct AudioClip;
}

namespace spartan
{
    // callback type for audio synthesis: generates stereo samples into buffer
    // parameters: output buffer (stereo interleaved), number of sample frames
    // runs on the sdl audio thread, so it must not block or allocate
    using SynthesisCallback     = std::function<void(float*, int)>;

    class AudioSource : public Component
    {
    public:
        bool StartsEarly() const override { return true; }
        AudioSource(Entity* entity);
        ~AudioSource();

        // component interface
        void Initialize() override;
        void Start() override;
        void Stop() override;
        void Remove() override;
        void Tick() override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;


        // Keeping this handle alive retains a decoded effect without creating a stream.
        struct ClipHandle { std::shared_ptr<audio_clip_cache::AudioClip> clip; };
        static ClipHandle PreloadAudioClip(const std::string& file_path, bool stereo);
        void SetAudioClip(const std::string& file_path);
        const std::string& GetAudioClipName() const { return m_name; };

        // synthesis mode - generates audio procedurally instead of playing a clip
        void SetSynthesisMode(bool enabled, SynthesisCallback callback = nullptr);
        bool IsSynthesisMode() const { return m_synthesis_mode; }
        void StartSynthesis();  // start synthesis playback
        void StopSynthesis();   // fade out, the stream is released once it is silent
        // native rate of the shared output device, synthesizers render at it so sdl never resamples
        static int GetDeviceSampleRate();

        bool IsPlaying() { return m_is_playing; }
        void PlayClip();
        void StopClip();
        float GetProgress() const;
        float GetDuration() const; // seconds, 0 without a clip

        // seconds into the clip that are audible now, the feed runs ahead of the speakers by the queued audio
        float GetPlaybackPosition() const;
        // jumps the clip to a time and drops whatever was queued so the jump is heard immediately
        void SetPlaybackPosition(float seconds);

        // the mixer group, auto resolves ambient beds to ambience and the rest to sfx
        AudioGroup GetGroup() const { return m_group; }
        void SetGroup(AudioGroup group);
        AudioGroup GetResolvedGroup() const;

        bool GetMute() const { return m_mute; }
        void SetMute(bool mute);

        bool GetPlayOnStart() const                   { return m_play_on_start; }
        void SetPlayOnStart(const bool play_on_start) { m_play_on_start = play_on_start; }

        bool GetLoop() const          { return m_loop; }
        void SetLoop(const bool loop) { m_loop = loop; }

        bool GetIs3d() const           { return m_is_3d; }
        void SetIs3d(const bool is_3d) { m_is_3d = is_3d; }

        // Stereo ambience follows the listener's weight in the Volume on this entity.
        bool GetAmbient() const { return m_ambient; }
        void SetAmbient(bool value);
        float GetAmbientGain() const { return m_ambient_gain; }
        // 0 region only, 1 cicadas, 2 vegetation birds, 3 exposed wind.
        uint32_t GetAmbientProfile() const { return m_ambient_profile; }
        void SetAmbientProfile(uint32_t value) { m_ambient_profile = value <= 3 ? value : 0; }
        float GetHabitatGain() const { return m_habitat_gain; }

        float GetVolume() const { return m_volume; }
        void SetVolume(float volume);

        float GetPitch() const { return m_pitch; }
        void SetPitch(const float pitch);

        // reverb
        bool GetReverbEnabled() const                     { return m_reverb_enabled; }
        void SetReverbEnabled(const bool enabled)         { m_reverb_enabled = enabled; }
        float GetReverbRoomSize() const                   { return m_reverb_room_size; }
        void SetReverbRoomSize(const float room_size);
        float GetReverbDecay() const                      { return m_reverb_decay; }
        void SetReverbDecay(const float decay);
        float GetReverbWet() const                        { return m_reverb_wet; }
        void SetReverbWet(const float wet);

    private:
        bool FeedAudioChunk(); // false when the stream has enough audio or playback has stopped
        void PublishSynthesisMix();
        void RenderSynthesis(SDL_AudioStream* stream, int bytes_needed);
        void DestroyStream();
        static void SynthesisStreamCallback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount);
        void TickAmbient(bool in_play_mode);
        void ApplyMixer();

        std::vector<float> m_stereo_chunk; // reused to avoid per-call allocation
        AudioGroup m_group                             = AudioGroup::Auto;
        float m_lowpass_l                              = 0.0f; // clip feed, main thread
        float m_lowpass_r                              = 0.0f;
        float m_mixer_gain                             = 1.0f; // SDL's default for a new stream
        float m_mixer_pitch                            = 1.0f;
        std::string m_name                             = "N/A";
        bool m_is_3d                                   = false;
        bool m_mute                                    = false;
        bool m_loop                                    = true;
        bool m_play_on_start                           = true;
        float m_volume                                 = 1.0f;
        float m_pitch                                  = 1.0f;
        float m_attenuation                            = 1.0f;
        float m_pan                                    = 0.0f; // -1.0 (left) to 1.0 (right)
        bool m_is_playing                              = false;
        bool m_auto_play_consumed                      = false; // gates play_on_start so it fires once per play session
        uint32_t m_position                            = 0; // in bytes
        SDL_AudioStream* m_stream                      = nullptr;
        float m_doppler_ratio                          = 1.0f;
        math::Vector3 position_previous                = math::Vector3::Zero;
        std::shared_ptr<audio_clip_cache::AudioClip> m_clip = nullptr;
        std::string m_file_path;
        bool m_ambient = false;
        uint32_t m_ambient_profile = 0;
        float m_habitat_gain = 1.0f;
        float m_ambient_gain = 0.0f;
        float m_ambient_target = 0.0f;
        float m_ambient_update_timer = 0.0f;

        // synthesis mode, the audio thread pulls; the main thread only publishes the mix below
        enum SynthesisState : int { synthesis_running = 0, synthesis_stopping, synthesis_silent };
        bool m_synthesis_mode                           = false;
        SynthesisCallback m_synthesis_callback          = nullptr;
        std::vector<float> m_synthesis_chunk;
        static constexpr uint32_t synthesis_chunk_frames = 512;
        int m_synthesis_rate                            = 48000;
        float m_synthesis_gain_l                        = 0.0f; // audio thread
        float m_synthesis_gain_r                        = 0.0f; // audio thread
        std::atomic<float> m_synthesis_target_l         { 0.0f };
        std::atomic<float> m_synthesis_target_r         { 0.0f };
        std::atomic<bool> m_synthesis_reverb            { false };
        std::atomic<float> m_synthesis_room_size        { 0.5f };
        std::atomic<float> m_synthesis_decay            { 0.5f };
        std::atomic<float> m_synthesis_wet              { 0.3f };
        std::atomic<int> m_synthesis_state              { synthesis_running };
        std::atomic<float> m_synthesis_muffle           { 0.0f };
        std::atomic<uint8_t> m_synthesis_group          { static_cast<uint8_t>(AudioGroup::Sfx) };
        float m_synthesis_lowpass_l                     = 0.0f; // audio thread
        float m_synthesis_lowpass_r                     = 0.0f; // audio thread

        // reverb state
        bool m_reverb_enabled         = false;
        float m_reverb_room_size      = 0.5f;  // 0.0 to 1.0, affects delay times
        float m_reverb_decay          = 0.5f;  // 0.0 to 1.0, feedback factor
        float m_reverb_wet            = 0.3f;  // 0.0 to 1.0, wet/dry mix
        std::vector<float> m_reverb_buffer_l;  // circular buffer for left channel
        std::vector<float> m_reverb_buffer_r;  // circular buffer for right channel
        uint32_t m_reverb_write_pos   = 0;     // write position in reverb buffers
        static constexpr uint32_t reverb_buffer_size = 48000; // ~1 second at 48khz

        // volume-driven reverb override
        bool m_volume_reverb_active = false;
    };
}
