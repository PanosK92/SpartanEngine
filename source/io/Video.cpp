/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#if defined(_WIN32)
#include "Video.h"
#include "../core/Window.h"
#include "../audio/AudioCapture.h"
#include "../rendering/Renderer.h"
#include "../rendering/RenderThread.h"
#include "../rhi/RHI_Texture.h"
#include <thread>

SP_WARNINGS_OFF
#include <Windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <SDL3/SDL.h>
SP_WARNINGS_ON

using namespace std;
using Microsoft::WRL::ComPtr;

namespace spartan::Video
{
    namespace
    {
        // Media Foundation timestamps are in 100 ns units. Capture time, not the
        // time a GPU fence completes, is what must line up with the microphone.
        constexpr int64_t second = 10'000'000;
        constexpr int64_t fps = 30;
        constexpr int64_t rate = AudioCapture::sample_rate;
        constexpr int pcm_stride = AudioCapture::channels * sizeof(int16_t);

        int64_t now()
        {
            return chrono::duration_cast<chrono::duration<int64_t, ratio<1, second>>>(chrono::steady_clock::now().time_since_epoch()).count();
        }

        mutex status_mutex;
        string last_error;
        atomic<int64_t> error_until = 0;
        string recording_path;

        void fail(const string& message)
        {
            SP_LOG_ERROR("Video: %s", message.c_str());
            lock_guard lock(status_mutex);
            last_error = message;
            error_until = now() + 4 * second;
        }

        void check(HRESULT result)
        {
            if (FAILED(result))
                throw result;
        }

        struct MediaSession
        {
            MediaSession()
            {
                static const HMODULE platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                static const HMODULE codecs = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!platform || !codecs)
                    throw runtime_error("Install the Windows Media Feature Pack to use video.");

                check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
                const HRESULT result = MFStartup(MF_VERSION);
                if (FAILED(result))
                {
                    CoUninitialize();
                    check(result);
                }
            }

            ~MediaSession()
            {
                MFShutdown();
                CoUninitialize();
            }
        };

        template<typename F>
        bool with_media(const char* action, F work)
        {
            try
            {
                MediaSession session;
                work();
                return true;
            }
            catch (HRESULT result)
            {
                char message[160];
                snprintf(message, sizeof(message), "Could not %s video (Windows error 0x%08lX).", action, static_cast<unsigned long>(result));
                fail(message);
            }
            catch (const exception& error)
            {
                fail(error.what());
            }
            return false;
        }

        ComPtr<IMFMediaType> media_type(const GUID& major, const GUID& subtype)
        {
            ComPtr<IMFMediaType> type;
            check(MFCreateMediaType(&type));
            check(type->SetGUID(MF_MT_MAJOR_TYPE, major));
            check(type->SetGUID(MF_MT_SUBTYPE, subtype));
            return type;
        }

        ComPtr<IMFMediaType> audio_type(bool compressed)
        {
            auto type = media_type(MFMediaType_Audio, compressed ? MFAudioFormat_AAC : MFAudioFormat_PCM);
            check(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCapture::channels));
            check(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate));
            check(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
            check(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, compressed ? 20000 : rate * pcm_stride));
            if (!compressed)
                check(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, pcm_stride));
            return type;
        }

        struct Frame
        {
            int64_t time = 0;
            vector<uint8_t> pixels;
        };

        struct Recorder
        {
            enum class State { idle, recording, saving };
            atomic<State> state = State::idle;
            thread worker;
            mutex queue_mutex;
            deque<Frame> frames;
            uint32_t width = 0, height = 0;
            atomic<int64_t> start = 0, stop = 0;
            int64_t last_request = -1, last_received = -1;
        } recorder;

        struct Encoder
        {
            ComPtr<IMFSinkWriter> writer;
            DWORD video = 0, audio = 0;

            void open(const filesystem::path& path, bool sound)
            {
                ComPtr<IMFAttributes> options;
                check(MFCreateAttributes(&options, 1));
                check(options->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, true));
                check(MFCreateSinkWriterFromURL(path.c_str(), nullptr, options.Get(), &writer));

                auto video_type = [](const GUID& format)
                {
                    auto type = media_type(MFMediaType_Video, format);
                    check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, recorder.width, recorder.height));
                    check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1));
                    check(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
                    check(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
                    check(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
                    check(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
                    return type;
                };
                auto h264 = video_type(MFVideoFormat_H264);
                check(h264->SetUINT32(MF_MT_AVG_BITRATE, clamp(recorder.width * recorder.height * 5u, 1500000u, 10000000u)));
                check(writer->AddStream(h264.Get(), &video));
                if (sound)
                    check(writer->AddStream(audio_type(true).Get(), &audio));

                check(writer->SetInputMediaType(video, video_type(MFVideoFormat_NV12).Get(), nullptr));
                if (sound)
                    check(writer->SetInputMediaType(audio, audio_type(false).Get(), nullptr));
                check(writer->BeginWriting());
            }

            void write(DWORD stream, const void* data, DWORD size, int64_t timestamp, int64_t duration)
            {
                ComPtr<IMFMediaBuffer> buffer;
                check(MFCreateMemoryBuffer(size, &buffer));
                BYTE* destination = nullptr;
                check(buffer->Lock(&destination, nullptr, nullptr));
                if (stream == video)
                {
                    const int w = recorder.width, h = recorder.height;
                    const bool converted = SDL_ConvertPixelsAndColorspace(w, h, SDL_PIXELFORMAT_BGRA32, SDL_COLORSPACE_SRGB, 0,
                        data, w * 4, SDL_PIXELFORMAT_NV12, SDL_COLORSPACE_BT709_LIMITED, 0, destination, w);
                    buffer->Unlock();
                    if (!converted)
                        throw runtime_error(SDL_GetError());
                }
                else
                {
                    memcpy(destination, data, size);
                    buffer->Unlock();
                }
                check(buffer->SetCurrentLength(size));
                ComPtr<IMFSample> sample;
                check(MFCreateSample(&sample));
                check(sample->AddBuffer(buffer.Get()));
                check(sample->SetSampleTime(timestamp));
                check(sample->SetSampleDuration(duration));
                check(writer->WriteSample(stream, sample.Get()));
            }
        };

        void encode(const filesystem::path& path, bool game, bool mic)
        {
            Encoder encoder;
            encoder.open(path, game || mic);
            AudioCapture capture;
            string error;
            if (!capture.Start(game, mic, error))
                throw runtime_error(error);

            const int64_t origin = now();
            recorder.start = origin;
            const DWORD video_size = recorder.width * recorder.height * 3 / 2;
            int64_t samples = 0;
            Frame pending;
            while (true)
            {
                const int64_t end = recorder.stop;
                const int64_t elapsed = max<int64_t>(0, (end ? end : now()) - origin);
                if (game || mic)
                {
                    // Keep audio running through slow or missed renders.
                    constexpr int64_t block = rate / 50;
                    const int64_t target = elapsed * rate / second;
                    while (target - samples >= (end ? 1 : block))
                    {
                        int16_t pcm[block * AudioCapture::channels];
                        const auto count = static_cast<uint32_t>(min(block, target - samples));
                        capture.Read(pcm, count);
                        const int64_t time = samples * second / rate;
                        samples += count;
                        encoder.write(encoder.audio, pcm, count * pcm_stride, time, samples * second / rate - time);
                    }
                    if (end)
                        capture.Stop();
                }

                Frame next;
                {
                    lock_guard lock(recorder.queue_mutex);
                    if (!recorder.frames.empty())
                    {
                        next = move(recorder.frames.front());
                        recorder.frames.pop_front();
                    }
                    else if (end && (recorder.last_received == recorder.last_request || now() - end > second / 3))
                    {
                        break;
                    }
                }
                if (next.pixels.empty())
                {
                    this_thread::sleep_for(chrono::milliseconds(3));
                    continue;
                }

                // Hold the previous image for the real gap between frames. This
                // avoids speeding up a walkthrough when the game dips below 30 Hz.
                if (!pending.pixels.empty())
                    encoder.write(encoder.video, pending.pixels.data(), video_size, pending.time, next.time - pending.time);
                else
                    next.time = 0;
                pending = move(next);
            }
            if (pending.pixels.empty())
                throw runtime_error("No frames were captured. Keep the game visible while recording.");

            encoder.write(encoder.video, pending.pixels.data(), video_size, pending.time,
                max<int64_t>(1, recorder.stop.load() - origin - pending.time));
            check(encoder.writer->Finalize());
        }

        void record(filesystem::path path, bool game, bool mic)
        {
            if (with_media("record", [&] { encode(path, game, mic); }))
            {
                SP_LOG_INFO("Saved video: %s", path.string().c_str());
            }
            else
            {
                error_code ec;
                filesystem::remove(path, ec);
                lock_guard lock(status_mutex);
                recording_path.clear();
            }
            lock_guard lock(recorder.queue_mutex);
            recorder.frames.clear();
            recorder.state = Recorder::State::idle;
        }

        struct Player
        {
            thread worker;
            atomic<bool> active = false, paused = false;
            atomic<int64_t> seek = -1, position = 0, duration = 0;
            mutex preview_mutex;
            vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
            shared_ptr<RHI_Texture> preview;
        } player;

        // The source reader and the SDL device stay on this thread. The editor
        // consumes only the latest decoded image, even when it is dragging a window.
        struct Decoder
        {
            ComPtr<IMFSourceReader> reader;
            unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)> output{nullptr, SDL_DestroyAudioStream};
            uint32_t width = 0, height = 0;
            uint32_t coded_height = 0;
            int64_t audio_until = 0;
            vector<uint8_t> rgba;
            bool video_done = false, audio_done = false;

            void open(const filesystem::path& path)
            {
                check(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
                PROPVARIANT duration = {};
                check(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &duration));
                player.duration = duration.uhVal.QuadPart;
                PropVariantClear(&duration);

                auto video = media_type(MFMediaType_Video, MFVideoFormat_NV12);
                check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, video.Get()));
                ComPtr<IMFMediaType> actual;
                check(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual));
                check(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height));
                if (width < 2 || height < 2 || width > 4096 || height > 4096 || ((width | height) & 1))
                    throw runtime_error("Unsupported recording dimensions.");
                coded_height = height;

                ComPtr<IMFMediaType> sound;
                if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &sound)))
                {
                    check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, audio_type(false).Get()));
                    const SDL_AudioSpec spec = { SDL_AUDIO_S16, AudioCapture::channels, AudioCapture::sample_rate };
                    output.reset(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr));
                    if (!output)
                        fail("No audio output device. Playing the video muted.");
                }
            }

            ComPtr<IMFSample> read(DWORD stream, int64_t& time)
            {
                ComPtr<IMFSample> sample;
                while (player.active && !sample)
                {
                    DWORD flags = 0;
                    check(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample));
                    if (flags & MF_SOURCE_READERF_ERROR)
                        throw runtime_error("Could not read this recording.");
                    if (stream == MF_SOURCE_READER_FIRST_VIDEO_STREAM && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
                    {
                        // The first decoded sample can include H.264 macroblock padding.
                        // NV12 chroma follows the padded Y plane, even for a cropped image.
                        ComPtr<IMFMediaType> type;
                        uint32_t coded_width = 0;
                        check(reader->GetCurrentMediaType(stream, &type));
                        check(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &coded_width, &coded_height));
                        if (coded_width != width || coded_height < height || coded_height > 4096 || (coded_height & 1))
                            throw runtime_error("Unsupported video format change.");
                    }
                    if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                        break;
                }
                return sample;
            }

            void queue_audio(int64_t position)
            {
                while (output && !audio_done && audio_until < position + second / 8)
                {
                    int64_t time = 0;
                    auto sample = read(MF_SOURCE_READER_FIRST_AUDIO_STREAM, time);
                    if (!sample)
                    {
                        audio_done = true;
                        return;
                    }
                    ComPtr<IMFMediaBuffer> buffer;
                    check(sample->ConvertToContiguousBuffer(&buffer));
                    BYTE* data = nullptr;
                    DWORD size = 0;
                    check(buffer->Lock(&data, nullptr, &size));
                    // Discard preroll after a seek or if the decoder fell behind.
                    const int64_t skip = max<int64_t>(0, (position - time) * rate / second) * pcm_stride;
                    audio_until = time + (size / pcm_stride) * second / rate;
                    if (skip < size)
                        SDL_PutAudioStreamData(output.get(), data + skip, static_cast<int>(size - skip));
                    buffer->Unlock();
                }
            }

            void show(IMFSample* sample)
            {
                ComPtr<IMFMediaBuffer> buffer;
                check(sample->ConvertToContiguousBuffer(&buffer));
                BYTE* data = nullptr;
                DWORD size = 0;
                rgba.resize(width * coded_height * 4);
                check(buffer->Lock(&data, nullptr, &size));
                const bool ok = size >= width * coded_height * 3 / 2 &&
                    SDL_ConvertPixelsAndColorspace(width, coded_height, SDL_PIXELFORMAT_NV12, SDL_COLORSPACE_BT709_LIMITED, 0,
                        data, width, SDL_PIXELFORMAT_RGBA32, SDL_COLORSPACE_SRGB, 0, rgba.data(), width * 4);
                buffer->Unlock();
                if (!ok)
                    throw runtime_error("Could not convert the decoded frame.");

                lock_guard lock(player.preview_mutex);
                player.width = width;
                player.height = height;
                player.pixels.swap(rgba);
            }

            void run()
            {
                ComPtr<IMFSample> next;
                int64_t frame_time = 0;
                int64_t origin = now();
                bool paused = false;
                bool prime = true;
                while (player.active)
                {
                    const int64_t target = player.seek.exchange(-1);
                    if (target >= 0)
                    {
                        PROPVARIANT value = {};
                        value.vt = VT_I8;
                        value.hVal.QuadPart = target;
                        if (output)
                        {
                            SDL_PauseAudioStreamDevice(output.get());
                            SDL_ClearAudioStream(output.get());
                        }
                        check(reader->SetCurrentPosition(GUID_NULL, value));
                        player.position = target;
                        audio_until = target;
                        video_done = audio_done = false;
                        next.Reset();
                        prime = true;
                    }
                    if (paused != player.paused)
                    {
                        paused = player.paused;
                        if (output)
                            SDL_PauseAudioStreamDevice(output.get());
                        origin = now() - player.position;
                        if (!paused && !prime && output)
                            SDL_ResumeAudioStreamDevice(output.get());
                    }
                    if (!paused || prime)
                    {
                        const int64_t position = prime ? player.position.load() : min(now() - origin, player.duration.load());
                        player.position = position;
                        queue_audio(position);
                        ComPtr<IMFSample> due;
                        while (!video_done && player.active && player.seek < 0)
                        {
                            if (!next)
                                next = read(MF_SOURCE_READER_FIRST_VIDEO_STREAM, frame_time);
                            if (!next)
                            {
                                video_done = true;
                                break;
                            }
                            if (frame_time > position && (!prime || due))
                                break;
                            due = move(next);
                        }
                        if (due)
                            show(due.Get());
                        if (prime)
                        {
                            origin = now() - position;
                            if (!paused && output)
                                SDL_ResumeAudioStreamDevice(output.get());
                            prime = false;
                        }
                        if (position >= player.duration)
                            player.paused = true;
                    }
                    this_thread::sleep_for(chrono::milliseconds(4));
                }
            }
        };
    }

    bool IsRecording() { return recorder.state == Recorder::State::recording; }
    bool IsSaving()    { return recorder.state == Recorder::State::saving; }
    string Directory() { return filesystem::current_path().string(); }
    string Path()      { lock_guard lock(status_mutex); return recording_path; }
    string Error()     { lock_guard lock(status_mutex); return last_error; }
    bool HasRecentError() { return error_until && now() < error_until; }

    vector<Clip> ListRecordings()
    {
        vector<Clip> clips;
        const filesystem::path active = IsRecording() || IsSaving() ? Path() : "";
        error_code ec;
        for (filesystem::directory_iterator it(Directory(), ec), end; !ec && it != end; it.increment(ec))
        {
            const auto& path = it->path();
            if (path == active || path.extension() != ".mp4" || !path.filename().native().starts_with(L"recording_"))
                continue;

            error_code file_error;
            const auto bytes = it->file_size(file_error);
            if (!file_error && bytes != 0)
                clips.push_back({path.string(), path.filename().string(), bytes});
        }
        // The timestamp in each file name sorts newest first.
        sort(clips.begin(), clips.end(), [](const Clip& a, const Clip& b) { return a.name > b.name; });
        return clips;
    }

    double Elapsed()
    {
        const int64_t start = recorder.start;
        const int64_t end = recorder.stop;
        return start ? max(0.0, static_cast<double>((end ? end : now()) - start) / second) : 0;
    }

    bool Start(bool game, bool mic)
    {
        if (recorder.state != Recorder::State::idle)
            return false;
        Close();
        if (recorder.worker.joinable())
            recorder.worker.join();

        const auto size = Renderer::GetResolutionOutput();
        if (!Renderer::CanRecordVideo() || size.x < 64 || size.y < 64)
        {
            fail("Wait for the game viewport to finish loading before recording.");
            return false;
        }

        const time_t stamp = time(nullptr);
        tm local = {};
        localtime_s(&local, &stamp);
        char stem[64];
        strftime(stem, sizeof(stem), "recording_%Y-%m-%d_%H-%M-%S", &local);
        filesystem::path path = filesystem::current_path() / (string(stem) + ".mp4");
        // Reserve the name before handing it to the writer. Two editor instances
        // can start a recording in the same project in the same second.
        for (int i = 1; ; i++)
        {
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
            {
                CloseHandle(file);
                break;
            }
            if (GetLastError() != ERROR_FILE_EXISTS)
            {
                fail("Could not create a recording in the project folder.");
                return false;
            }
            path = filesystem::current_path() / (string(stem) + "_" + to_string(i) + ".mp4");
        }
        {
            lock_guard lock(status_mutex);
            last_error.clear();
            error_until = 0;
            recording_path = path.string();
        }

        lock_guard lock(recorder.queue_mutex);
        const auto scale = min({1.0f, 1920.0f / size.x, 1080.0f / size.y});
        // 64 pixels = one D3D12 row-pitch alignment unit. NV12 needs even heights.
        recorder.width  = max(64u, static_cast<uint32_t>(size.x * scale) / 64 * 64);
        recorder.height = max(2u, static_cast<uint32_t>(round(size.y * recorder.width / size.x / 2)) * 2);
        recorder.last_request = recorder.last_received = -1;
        recorder.start = recorder.stop = 0;
        recorder.state = Recorder::State::recording;
        recorder.worker = thread(record, path, game, mic);
        return true;
    }

    void Stop()
    {
        lock_guard lock(recorder.queue_mutex);
        if (IsRecording())
        {
            recorder.stop = now();
            recorder.state = Recorder::State::saving;
        }
    }

    bool RequestFrame(uint32_t& width, uint32_t& height, uint64_t& timestamp)
    {
        if (!IsRecording())
            return false;

        lock_guard lock(recorder.queue_mutex);
        const int64_t start = recorder.start;
        const int64_t time = now();
        if (!start || !IsRecording() || recorder.frames.size() >= 3 ||
            (time - start) * fps / second == recorder.last_request)
            return false;

        recorder.last_request = (time - start) * fps / second;
        timestamp = static_cast<uint64_t>(time);
        width = recorder.width;
        height = recorder.height;
        return true;
    }

    void SubmitFrame(const uint8_t* bgra, uint32_t width, uint32_t height, uint64_t timestamp)
    {
        lock_guard lock(recorder.queue_mutex);
        const int64_t start = recorder.start;
        const int64_t elapsed = static_cast<int64_t>(timestamp) - start;
        if (recorder.state == Recorder::State::idle || !start || elapsed < 0 ||
            width != recorder.width || height != recorder.height || elapsed * fps / second <= recorder.last_received)
            return;

        recorder.last_received = elapsed * fps / second;
        if (recorder.frames.size() < 3)
            recorder.frames.push_back({ elapsed, vector<uint8_t>(bgra, bgra + width * height * 4) });
    }

    void Play(const string& path)
    {
        if (recorder.state != Recorder::State::idle)
            return;
        Close();
        {
            lock_guard lock(status_mutex);
            last_error.clear();
            error_until = 0;
        }
        player.position = player.duration = 0;
        player.seek = -1;
        player.paused = false;
        player.active = true;
        player.worker = thread([path]
        {
            with_media("play", [&]
            {
                Decoder decoder;
                decoder.open(path);
                decoder.run();
            });
            player.active = false;
        });
    }

    void Close()
    {
        player.active = false;
        if (player.worker.joinable())
            player.worker.join();
        player.pixels.clear();
    }

    void Pause(bool paused)
    {
        if (!paused && player.position >= player.duration)
            Seek(0);
        player.paused = paused;
    }

    bool IsPaused()        { return player.paused; }
    bool IsPlaying()       { return player.active; }
    double Position()      { return static_cast<double>(player.position) / second; }
    double Duration()      { return static_cast<double>(player.duration) / second; }
    RHI_Texture* Preview() { return player.preview.get(); }

    void Seek(double seconds)
    {
        player.seek = static_cast<int64_t>(clamp(seconds, 0.0, Duration()) * second);
    }

    void Tick()
    {
        if (!player.active)
        {
            if (player.preview)
            {
                RenderThread::WaitForIdle();
                player.preview.reset();
            }
            return;
        }

        lock_guard lock(player.preview_mutex);
        if (player.pixels.empty() || Window::IsMinimized() || !Renderer::CanRecordVideo())
            return;
        const uint32_t w = player.width, h = player.height;
        if (!player.preview || player.preview->GetWidth() != w || player.preview->GetHeight() != h)
        {
            RenderThread::WaitForIdle();
            player.preview = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, w, h, 1, 1, RHI_Format::R8G8B8A8_Unorm,
                RHI_Texture_Srv | RHI_Texture_Rtv, "video_preview");
        }
        Renderer::QueueTextureRegionUpload(player.preview, 0, 0, w, h, player.pixels.data());
        player.pixels.clear();
    }

    void Shutdown()
    {
        Stop();
        if (recorder.worker.joinable())
            recorder.worker.join();
        Close();
        player.preview.reset();
    }
}
#endif
