/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "video.h"

#if defined(_WIN32)
#include "video_media.h"
#include "video_edit.h"
#include "../core/window.h"
#include "../audio/audio_capture.h"
#include "../input/input.h"
#include "../world/entity.h"
#include "../world/components/camera.h"
#include "../rendering/renderer.h"
#include "../rendering/render_thread.h"
#include "../rhi/texture.h"
#include "../rhi/viewport.h"
#include <thread>

SP_WARNINGS_OFF
#include <strmif.h>
#include <codecapi.h>
#include <SDL3/SDL.h>
SP_WARNINGS_ON

using namespace std;
using Microsoft::WRL::ComPtr;

namespace spartan::Video
{
    struct CursorSnapshot
    {
        HICON icon = nullptr;
        math::Vector2 position, scale;

        ~CursorSnapshot()
        {
            if (icon)
                DestroyIcon(icon);
        }
    };

    namespace
    {
        using media::check;
        using media::MediaSession;
        using media::media_type;

        // Media Foundation timestamps are in 100 ns units. Capture time, not the
        // time a GPU fence completes, is what must line up with the microphone.
        constexpr int64_t second = 10'000'000;
        constexpr int64_t fps = 60;
        constexpr uint32_t encoder_quality = 95; // 0 to 100, bits go where the picture needs them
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

        ComPtr<IMFMediaType> audio_type(bool compressed)
        {
            auto type = media_type(MFMediaType_Audio, compressed ? MFAudioFormat_AAC : MFAudioFormat_PCM);
            check(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCapture::channels));
            check(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate));
            check(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
            check(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, compressed ? 24000 : rate * pcm_stride));
            if (!compressed)
                check(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, pcm_stride));
            return type;
        }

        shared_ptr<CursorSnapshot> snapshot_cursor(uint32_t width, uint32_t height)
        {
            if (!capture_cursor || Engine::IsHeadless() || !Input::GetMouseCursorVisible() || !SDL_GetMouseFocus())
                return {};

            const bool editor = Engine::IsFlagSet(EngineMode::EditorVisible);
            // A game HUD can block gameplay input while still showing the pointer.
            if (editor && !Input::GetMouseIsInViewport())
                return {};

            const float w = editor ? Renderer::GetViewport().width : static_cast<float>(Window::GetWidth());
            const float h = editor ? Renderer::GetViewport().height : static_cast<float>(Window::GetHeight());
            const auto position = editor ? Input::GetMousePositionRelativeToEditorViewport() : Input::GetMousePositionRelativeToWindow();
            if (position.x < 0 || position.y < 0 || position.x >= w || position.y >= h)
                return {};

            CURSORINFO info = { sizeof(CURSORINFO) };
            if (!GetCursorInfo(&info) || !(info.flags & CURSOR_SHOWING) || !info.hCursor)
                return {};

            auto cursor = make_shared<CursorSnapshot>();
            cursor->icon = CopyIcon(info.hCursor);
            cursor->position = position;
            cursor->scale = { width / w, height / h };
            return cursor;
        }

        // Draw on the encoder thread. Only the pixels under the cursor need to
        // visit GDI, which handles both alpha cursors and monochrome XOR masks.
        void draw_cursor(const CursorSnapshot& cursor, uint8_t* nv12, int width, int height)
        {
            ICONINFO info = {};
            if (!cursor.icon || !GetIconInfo(cursor.icon, &info))
                return;

            BITMAP bitmap = {};
            GetObjectW(info.hbmColor ? info.hbmColor : info.hbmMask, sizeof(bitmap), &bitmap);
            if (info.hbmColor)
                DeleteObject(info.hbmColor);
            else
                bitmap.bmHeight /= 2; // monochrome cursors stack two masks
            DeleteObject(info.hbmMask);

            const int x = lround((cursor.position.x - info.xHotspot) * cursor.scale.x);
            const int y = lround((cursor.position.y - info.yHotspot) * cursor.scale.y);
            const int w = lround(bitmap.bmWidth * cursor.scale.x);
            const int h = lround(bitmap.bmHeight * cursor.scale.y);
            // Two by two pixels share their color, so the patch starts and ends on even ones.
            const int left = max(0, x) & ~1, top = max(0, y) & ~1;
            const int cols = min(width, (x + w + 1) & ~1) - left, rows = min(height, (y + h + 1) & ~1) - top;
            if (cols <= 0 || rows <= 0)
                return;

            BITMAPINFO dib = {};
            dib.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            dib.bmiHeader.biWidth = cols;
            dib.bmiHeader.biHeight = -rows;
            dib.bmiHeader.biPlanes = 1;
            dib.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            HBITMAP patch = CreateDIBSection(nullptr, &dib, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!patch)
                return;

            HDC dc = CreateCompatibleDC(nullptr);
            if (dc && SelectObject(dc, patch))
            {
                vector<uint8_t> yuv(cols * rows * 3 / 2);
                auto frame_row = [&](int i) { return nv12 + (i < rows ? top + i : height + top / 2 + i - rows) * width + left; };
                for (int i = 0; i < rows * 3 / 2; ++i)
                    memcpy(yuv.data() + i * cols, frame_row(i), cols);
                if (SDL_ConvertPixelsAndColorspace(cols, rows, SDL_PIXELFORMAT_NV12, SDL_COLORSPACE_BT709_LIMITED, 0, yuv.data(), cols,
                        SDL_PIXELFORMAT_BGRA32, SDL_COLORSPACE_SRGB, 0, bits, cols * 4) &&
                    DrawIconEx(dc, x - left, y - top, cursor.icon, w, h, 0, nullptr, DI_NORMAL) && GdiFlush() &&
                    SDL_ConvertPixelsAndColorspace(cols, rows, SDL_PIXELFORMAT_BGRA32, SDL_COLORSPACE_SRGB, 0, bits, cols * 4,
                        SDL_PIXELFORMAT_NV12, SDL_COLORSPACE_BT709_LIMITED, 0, yuv.data(), cols))
                {
                    for (int i = 0; i < rows * 3 / 2; ++i)
                        memcpy(frame_row(i), yuv.data() + i * cols, cols);
                }
            }
            if (dc)
                DeleteDC(dc);
            DeleteObject(patch);
        }

        struct Frame
        {
            int64_t slot = 0; // position on the 60 Hz grid
            shared_ptr<const uint8_t> nv12;
            shared_ptr<CursorSnapshot> cursor;
        };

        struct Recorder
        {
            enum class State { idle, recording, saving };
            atomic<State> state = State::idle;
            thread worker;
            mutex queue_mutex;
            deque<Frame> frames;
            uint32_t width = 0, height = 0, stride = 0;
            uint32_t source_width = 0, source_height = 0;
            int64_t start = 0, stop = 0, paused_at = 0, paused_time = 0;
            int64_t last_request = -1, last_received = -1;
            bool mic = false;
            atomic<AudioCapture::Levels> levels = {};
            AudioCapture capture;
            AudioCapture::Mix mix = {};
            vector<Marker> markers;
            int64_t marker_until = 0;

            // Under queue_mutex, all media, UI and marker times use the same clock.
            // Keep stop as a wall timestamp for the GPU readback timeout.
            int64_t elapsed() const
            {
                const int64_t end = paused_at ? paused_at : (stop ? stop : now());
                return start ? max<int64_t>(0, end - start - paused_time) : 0;
            }
        } recorder;

        AudioCapture::Mix recording_mix()
        {
            return { game_volume, desktop_volume, microphone_volume, duck_game_audio, max_reduction_db, level_microphone, remove_breaths, remove_noise };
        }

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
                    check(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
                    check(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
                    check(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
                    return type;
                };
                auto h264 = video_type(MFVideoFormat_H264);
                // Without a profile Windows picks Baseline, which looks far worse at the same size.
                check(h264->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
                check(h264->SetUINT32(MF_MT_AVG_BITRATE, media::video_bitrate(recorder.width, recorder.height, fps)));
                check(writer->AddStream(h264.Get(), &video));
                if (sound)
                    check(writer->AddStream(audio_type(true).Get(), &audio));

                // Constant quality instead of a fixed bitrate. YouTube and X encode the video again, and
                // whatever a bitrate cap smears in fast or dark scenes gets smeared twice.
                ComPtr<IMFAttributes> quality;
                check(MFCreateAttributes(&quality, 3));
                check(quality->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality));
                check(quality->SetUINT32(CODECAPI_AVEncCommonQuality, encoder_quality));
                check(quality->SetUINT32(CODECAPI_AVEncMPVGOPSize, fps / 2));
                const auto nv12 = video_type(MFVideoFormat_NV12);
                if (FAILED(writer->SetInputMediaType(video, nv12.Get(), quality.Get())))
                {
                    SP_LOG_WARNING("The video encoder has no quality mode, using a fixed bitrate");
                    check(writer->SetInputMediaType(video, nv12.Get(), nullptr));
                }
                if (sound)
                    check(writer->SetInputMediaType(audio, audio_type(false).Get(), nullptr));
                check(writer->BeginWriting());
            }

            // Pack a readback into memory the encoder can keep, so the GPU buffer is free again right away.
            ComPtr<IMFMediaBuffer> image(const Frame& frame)
            {
                const uint32_t w = recorder.width, h = recorder.height, rows = h * 3 / 2;
                ComPtr<IMFMediaBuffer> buffer;
                check(MFCreateMemoryBuffer(w * rows, &buffer));
                BYTE* destination = nullptr;
                check(buffer->Lock(&destination, nullptr, nullptr));
                for (uint32_t y = 0; y < rows; ++y)
                    memcpy(destination + y * w, frame.nv12.get() + y * recorder.stride, w);
                if (frame.cursor)
                    draw_cursor(*frame.cursor, destination, w, h);
                buffer->Unlock();
                check(buffer->SetCurrentLength(w * rows));
                return buffer;
            }

            void write_video(IMFMediaBuffer* buffer, int64_t slot)
            {
                const int64_t time = slot * second / fps;
                write(video, buffer, time, (slot + 1) * second / fps - time);
            }

            void write_audio(const void* data, DWORD size, int64_t timestamp, int64_t duration)
            {
                ComPtr<IMFMediaBuffer> buffer;
                check(MFCreateMemoryBuffer(size, &buffer));
                BYTE* destination = nullptr;
                check(buffer->Lock(&destination, nullptr, nullptr));
                memcpy(destination, data, size);
                buffer->Unlock();
                check(buffer->SetCurrentLength(size));
                write(audio, buffer.Get(), timestamp, duration);
            }

            void write(DWORD stream, IMFMediaBuffer* buffer, int64_t timestamp, int64_t duration)
            {
                ComPtr<IMFSample> sample;
                check(MFCreateSample(&sample));
                check(sample->AddBuffer(buffer));
                check(sample->SetSampleTime(timestamp));
                check(sample->SetSampleDuration(duration));
                check(writer->WriteSample(stream, sample.Get()));
            }
        };

        void encode(const filesystem::path& path, bool game, bool mic, bool desktop)
        {
            const bool sound = game || mic || desktop;
            Encoder encoder;
            encoder.open(path, sound);
            AudioCapture& capture = recorder.capture;
            string error;
            if (!capture.Start(game, mic, desktop, error))
                throw runtime_error(error);

            {
                lock_guard lock(recorder.queue_mutex);
                recorder.start = now();
                if (recorder.paused_at)
                {
                    recorder.paused_at = recorder.start;
                    if (!capture.Pause(true))
                        throw runtime_error("Could not pause microphone capture.");
                }
            }
            const int64_t delay = capture.Delay();
            int64_t samples = 0, elapsed = 0;
            ComPtr<IMFMediaBuffer> image;
            int64_t slot = 0; // next one to write
            while (true)
            {
                int64_t end;
                bool paused;
                AudioCapture::Mix mix;
                {
                    lock_guard lock(recorder.queue_mutex);
                    end = recorder.stop;
                    elapsed = recorder.elapsed();
                    paused = recorder.paused_at != 0;
                    mix = recorder.mix;
                }
                if (sound)
                {
                    // Keep audio running through slow or missed renders.
                    constexpr int64_t block = AudioCapture::packet_frames;
                    // The capture runs late, drop its silent start and read past the end to stay in step with the video.
                    const int64_t target = elapsed * rate / second + (end ? delay : 0);
                    while (target - samples >= (end || paused ? 1 : block))
                    {
                        int16_t pcm[block * AudioCapture::channels];
                        const auto count = static_cast<uint32_t>(min(block, target - samples));
                        recorder.levels = capture.Read(pcm, count, mix);
                        const int64_t skip = clamp<int64_t>(delay - samples, 0, count);
                        const int64_t time = (samples + skip - delay) * second / rate;
                        samples += count;
                        if (skip < count)
                        {
                            encoder.write_audio(pcm + skip * AudioCapture::channels, static_cast<DWORD>((count - skip) * pcm_stride), time, (samples - delay) * second / rate - time);
                        }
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
                // Every slot gets a frame, so players and sites see a constant 60 fps. The previous image
                // fills in when the game runs slower, and during a stall so that the audio never waits for video.
                if (!next.nv12)
                {
                    if (image && elapsed * fps / second - slot > fps / 2)
                        encoder.write_video(image.Get(), slot++);
                    else
                        this_thread::sleep_for(chrono::milliseconds(3));
                    continue;
                }
                if (image && next.slot < slot)
                    continue;

                auto latest = encoder.image(next);
                next.nv12.reset();
                for (; image && slot < next.slot; ++slot)
                    encoder.write_video(image.Get(), slot);
                // The first image also covers the moment before it arrived.
                for (; slot <= next.slot; ++slot)
                    encoder.write_video(latest.Get(), slot);
                image = move(latest);
            }
            if (!image)
                throw runtime_error("No frames were captured. Keep the game visible while recording.");

            for (const int64_t end = elapsed * fps / second; slot < end; ++slot)
                encoder.write_video(image.Get(), slot);
            check(encoder.writer->Finalize());
        }

        void record(filesystem::path path, bool game, bool mic, bool desktop)
        {
            const bool saved_video = with_media("record", [&] { encode(path, game, mic, desktop); });
            // An encoder failure can bypass Stop. Exclude further pause requests
            // before destroying the worker's streams in that case too.
            {
                lock_guard lock(recorder.queue_mutex);
                recorder.state = Recorder::State::saving;
            }
            recorder.capture.Stop();
            if (saved_video)
            {
                const string saved = Path();
                SP_LOG_INFO("Saved video: %s", saved.c_str());
                // The clip is already finalized. A notes error must not discard the video.
                try
                {
                    SaveCapture(saved, recorder.markers, mic);
                }
                catch (const exception& error)
                {
                    fail(string("Video saved, but feedback could not be saved. ") + error.what());
                }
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
            atomic<float> speed = 1.0f;
            atomic<int64_t> seek = -1, position = 0, duration = 0;
            mutex preview_mutex;
            vector<uint8_t> pixels, displayed;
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

            int64_t open_video(const string& path)
            {
                const filesystem::path file = u8string(path.begin(), path.end());
                check(MFCreateSourceReaderFromURL(file.c_str(), nullptr, &reader));
                PROPVARIANT duration = {};
                check(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &duration));
                const int64_t length = duration.uhVal.QuadPart;
                PropVariantClear(&duration);

                auto video = media_type(MFMediaType_Video, MFVideoFormat_NV12);
                check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, video.Get()));
                ComPtr<IMFMediaType> actual;
                check(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual));
                check(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height));
                if (width < 2 || height < 2 || width > 4096 || height > 4096 || ((width | height) & 1))
                    throw runtime_error("Unsupported recording dimensions.");
                coded_height = height;
                return length;
            }

            void open_audio()
            {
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
                while (!sample)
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
                while (output && !audio_done && player.active && player.seek < 0 && audio_until < position + second / 8)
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

            void convert(IMFSample* sample)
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
            }

            void run()
            {
                ComPtr<IMFSample> next;
                int64_t frame_time = 0;
                int64_t origin = now();
                int64_t offset = 0;
                float speed = 1.0f;
                bool paused = false;
                bool prime = true;
                while (player.active)
                {
                    // The editor can jump straight to a marker before open_video
                    // has returned a duration. Clamp on this thread once known.
                    const int64_t target = min(player.seek.exchange(-1), player.duration.load());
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
                    const float requested_speed = player.speed;
                    const bool requested_pause = player.paused;
                    if (paused != requested_pause || speed != requested_speed)
                    {
                        paused = requested_pause;
                        speed = requested_speed;
                        // Rebase on the current media timestamp so a rate change
                        // never rescales time already played. SDL uses the same
                        // ratio on queued and future samples, including after seek.
                        offset = player.position;
                        origin = now();
                        if (output)
                        {
                            if (!SDL_SetAudioStreamFrequencyRatio(output.get(), speed))
                                throw runtime_error(SDL_GetError());
                            if (paused)
                                SDL_PauseAudioStreamDevice(output.get());
                            else if (!prime)
                                SDL_ResumeAudioStreamDevice(output.get());
                        }
                    }
                    if (!paused || prime)
                    {
                        const int64_t elapsed = static_cast<int64_t>(static_cast<double>(now() - origin) * speed);
                        const int64_t position = prime ? player.position.load() : min(offset + elapsed, player.duration.load());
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
                        {
                            convert(due.Get());
                            lock_guard lock(player.preview_mutex);
                            player.width = width;
                            player.height = height;
                            player.pixels.swap(rgba);
                        }
                        if (prime)
                        {
                            offset = position;
                            origin = now();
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
    string Path()      { lock_guard lock(status_mutex); return recording_path; }
    string Error()     { lock_guard lock(status_mutex); return last_error; }
    bool HasRecentError() { return error_until && now() < error_until; }

    double Elapsed()
    {
        lock_guard lock(recorder.queue_mutex);
        return static_cast<double>(recorder.elapsed()) / second;
    }

    bool IsMicrophoneActive()
    {
        lock_guard lock(recorder.queue_mutex);
        return IsRecording() && recorder.mic && recorder.start && !recorder.paused_at;
    }

    float MicLevel()
    {
        return IsMicrophoneActive() ? recorder.levels.load().mic_peak : 0.0f;
    }

    float GameReductionDb()
    {
        return IsMicrophoneActive() ? recorder.levels.load().reduction_db : 0.0f;
    }

    bool IsRecordingPaused()
    {
        lock_guard lock(recorder.queue_mutex);
        return IsRecording() && recorder.paused_at;
    }

    void PauseRecording(bool paused)
    {
        lock_guard lock(recorder.queue_mutex);
        if (!IsRecording() || paused == (recorder.paused_at != 0))
            return;

        if (recorder.start && !recorder.capture.Pause(paused))
        {
            recorder.stop = now();
            recorder.state = Recorder::State::saving;
            fail("Could not change the microphone state. Stopping the recording.");
            return;
        }
        if (paused)
        {
            recorder.paused_at = now();
        }
        else
        {
            if (recorder.start)
                recorder.paused_time += now() - recorder.paused_at;
            recorder.paused_at = 0;
            recorder.levels.store({});
        }
    }

    void AddMarker()
    {
        lock_guard lock(recorder.queue_mutex);
        if (!IsRecording() || recorder.paused_at)
            return;

        Marker& marker = recorder.markers.emplace_back();
        marker.seconds = static_cast<double>(recorder.elapsed()) / second;
        marker.text = "Moment " + to_string(recorder.markers.size());
        if (!World::IsLoadingFromFile())
        {
            marker.world = World::GetFilePath();
            if (Camera* camera = World::GetCamera(); camera && camera->GetEntity())
            {
                marker.camera   = true;
                marker.position = camera->GetEntity()->GetPosition();
                marker.rotation = camera->GetEntity()->GetRotation();
            }
        }
        recorder.marker_until = now() + second;
    }

    unsigned MarkerCount()
    {
        lock_guard lock(recorder.queue_mutex);
        return static_cast<unsigned>(recorder.markers.size());
    }

    bool HasRecentMarker()
    {
        lock_guard lock(recorder.queue_mutex);
        return IsRecording() && now() < recorder.marker_until;
    }

    bool Start(bool game, bool mic, bool desktop)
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

        const string directory = Directory();
        const filesystem::path folder = u8string(directory.begin(), directory.end());
        error_code ec;
        filesystem::create_directories(folder, ec);
        if (ec)
        {
            fail("Could not create the recordings folder. " + ec.message());
            return false;
        }
        const string stem = RecordingStem();
        filesystem::path path;
        // Reserve the name before handing it to the writer. Two editor instances
        // can start in the same second. Preserve orphaned notes as well.
        for (int i = 0; ; i++)
        {
            const string filename = stem + (i ? "_" + to_string(i) : "") + ".mp4";
            path = folder / u8string(filename.begin(), filename.end());
            if (filesystem::exists(path.native() + L".notes.xml", ec))
                continue;
            if (ec)
            {
                fail("Could not check the recordings folder. " + ec.message());
                return false;
            }
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
            {
                CloseHandle(file);
                break;
            }
            if (GetLastError() != ERROR_FILE_EXISTS)
            {
                fail("Could not create a video in the recordings folder.");
                return false;
            }
        }
        {
            lock_guard lock(status_mutex);
            last_error.clear();
            error_until = 0;
            const auto utf8 = path.u8string();
            recording_path.assign(utf8.begin(), utf8.end());
        }

        lock_guard lock(recorder.queue_mutex);
        // Native pixels, up to 4K. A smaller view is enlarged, YouTube keeps its better codecs for 1440p and up.
        const float scale = min({max(1.0f, 1440.0f / size.y), 3840.0f / size.x, 2160.0f / size.y});
        recorder.source_width  = static_cast<uint32_t>(round(size.x * scale));
        recorder.source_height = static_cast<uint32_t>(round(size.y * scale));
        // The encoder works in blocks of 16 and NV12 needs even heights. Crop those last pixels, scaling would blur all of them.
        recorder.width  = max(64u, recorder.source_width / 16 * 16);
        recorder.height = max(64u, recorder.source_height / 2 * 2);
        recorder.stride = (recorder.width + 255) / 256 * 256; // D3D12 row pitch
        recorder.last_request = recorder.last_received = -1;
        recorder.start = recorder.stop = recorder.paused_at = recorder.paused_time = 0;
        recorder.markers.clear();
        recorder.marker_until = 0;
        recorder.mic = mic;
        recorder.levels.store({});
        recorder.mix = recording_mix();
        recorder.state = Recorder::State::recording;
        recorder.worker = thread(record, path, game, mic, desktop);
        return true;
    }

    void Stop()
    {
        lock_guard lock(recorder.queue_mutex);
        if (IsRecording())
        {
            recorder.stop = now();
            recorder.state = Recorder::State::saving;
            if (recorder.start && !recorder.paused_at)
                recorder.capture.Pause(true);
        }
    }

    bool RequestFrame(FrameRequest& request)
    {
        if (!IsRecording())
            return false;

        lock_guard lock(recorder.queue_mutex);
        const int64_t elapsed = recorder.elapsed();
        if (!recorder.start || !IsRecording() || recorder.paused_at || recorder.frames.size() >= queue_max ||
            elapsed * fps / second == recorder.last_request)
            return false;

        // Bake pauses into the source timestamp. Readback can arrive after a resume.
        recorder.last_request = elapsed * fps / second;
        request.timestamp = static_cast<uint64_t>(recorder.start + elapsed);
        request.width = recorder.width;
        request.height = recorder.height;
        request.source_width = recorder.source_width;
        request.source_height = recorder.source_height;
        request.stride = recorder.stride;
        request.cursor = snapshot_cursor(request.width, request.height);
        return true;
    }

    void SubmitFrame(shared_ptr<const uint8_t> nv12, const FrameRequest& request)
    {
        lock_guard lock(recorder.queue_mutex);
        const int64_t start = recorder.start;
        const int64_t elapsed = static_cast<int64_t>(request.timestamp) - start;
        if (recorder.state == Recorder::State::idle || !start || elapsed < 0 ||
            request.width != recorder.width || request.height != recorder.height || elapsed * fps / second <= recorder.last_received)
            return;

        recorder.last_received = elapsed * fps / second;
        if (recorder.frames.size() < queue_max)
            recorder.frames.push_back({ recorder.last_received, move(nv12), request.cursor });
    }

    bool ReadThumbnail(const string& path, double& duration, vector<uint8_t>& rgba, uint32_t& width, uint32_t& height)
    {
        try
        {
            // No audio device, playback state or editor error popup for library scans.
            MediaSession session;
            Decoder decoder;
            duration = static_cast<double>(decoder.open_video(path)) / second;
            int64_t time = 0;
            auto sample = decoder.read(MF_SOURCE_READER_FIRST_VIDEO_STREAM, time);
            if (!sample)
                return false;
            // Avoid blank startup frames in older recordings. Bound the decode
            // cost even for imported high-frame-rate videos.
            for (int i = 0; i < 8 && time < min(0.25, duration * 0.25) * second; ++i)
            {
                auto next = decoder.read(MF_SOURCE_READER_FIRST_VIDEO_STREAM, time);
                if (!next)
                    break;
                sample = move(next);
            }
            decoder.convert(sample.Get());

            using Surface = unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
            Surface frame(SDL_CreateSurfaceFrom(decoder.width, decoder.height, SDL_PIXELFORMAT_RGBA32,
                decoder.rgba.data(), decoder.width * 4), SDL_DestroySurface);
            if (!frame)
                return false;
            const float scale = min({1.0f, 160.0f / decoder.width, 90.0f / decoder.height});
            width  = max(1u, static_cast<uint32_t>(round(decoder.width * scale)));
            height = max(1u, static_cast<uint32_t>(round(decoder.height * scale)));
            Surface thumb(SDL_ScaleSurface(frame.get(), width, height, SDL_SCALEMODE_LINEAR), SDL_DestroySurface);
            if (!thumb)
                return false;
            rgba.resize(width * height * 4);
            for (uint32_t y = 0; y < height; ++y)
                memcpy(rgba.data() + y * width * 4, static_cast<const uint8_t*>(thumb->pixels) + y * thumb->pitch, width * 4);
            return true;
        }
        catch (HRESULT) {}
        catch (const exception&) {}
        return false;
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
                player.duration = decoder.open_video(path);
                decoder.open_audio();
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
        vector<uint8_t>().swap(player.pixels);
        vector<uint8_t>().swap(player.displayed);
    }

    void Pause(bool paused)
    {
        if (!paused && player.duration > 0 && player.position >= player.duration && player.seek < 0)
            Seek(0);
        player.paused = paused;
    }

    bool IsPaused()        { return player.paused; }
    bool IsPlaying()       { return player.active; }
    double Position()      { return static_cast<double>(player.position) / second; }
    double Duration()      { return static_cast<double>(player.duration) / second; }
    RHI_Texture* Preview() { return player.displayed.empty() ? nullptr : player.preview.get(); }
    float PlaybackSpeed()  { return player.speed; }

    void SetPlaybackSpeed(float speed)
    {
        player.speed = isfinite(speed) ? clamp(speed, 0.5f, 2.0f) : 1.0f;
    }

    bool CopyPreview(uint32_t& width, uint32_t& height, vector<uint8_t>& rgba)
    {
        if (!Preview())
            return false;
        width = player.preview->GetWidth();
        height = player.preview->GetHeight();
        rgba.assign(player.displayed.data(), player.displayed.data() + width * height * 4);
        return true;
    }

    void Seek(double seconds)
    {
        if (isfinite(seconds))
            player.seek = static_cast<int64_t>(clamp(seconds, 0.0, static_cast<double>(INT64_MAX / second)) * second);
    }

    void Tick()
    {
        TickLibrary();
        if (IsRecording())
        {
            lock_guard lock(recorder.queue_mutex);
            recorder.mix = recording_mix();
        }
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
        // Keep exactly what the user can see, not a newer frame from the decoder.
        player.displayed.swap(player.pixels);
        player.pixels.clear();
    }

    void Shutdown()
    {
        Stop();
        if (recorder.worker.joinable())
            recorder.worker.join();
        Close();
        player.preview.reset();
        ShutdownLibrary();
    }
}
#else
namespace spartan::Video
{
    // Recording needs Media Foundation. Elsewhere it never starts, so the renderer is never asked for a frame.
    bool IsRecording()               { return false; }
    bool IsSaving()                  { return false; }
    bool RequestFrame(FrameRequest&) { return false; }
    void SubmitFrame(std::shared_ptr<const uint8_t>, const FrameRequest&) {}
}
#endif
