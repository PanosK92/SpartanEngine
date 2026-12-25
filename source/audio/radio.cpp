/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include "radio.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/components/audio_source.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#ifdef _WIN32
#include "../video/video_media.h"
#include <winhttp.h>
#include <propsys.h>
#include <shobjidl.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "propsys.lib")
#endif
SP_WARNINGS_OFF
#include <SDL3/SDL_audio.h>
#include <SDL3/dr_mp3.h>
SP_WARNINGS_ON
//======================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan::radio
{
    namespace
    {
        using clock = chrono::steady_clock;

        constexpr const char* playlist_name = "stations.m3u";

        filesystem::path to_path(const string& text)
        {
            return filesystem::path(u8string(text.begin(), text.end()));
        }

        string to_text(const filesystem::path& path)
        {
            const u8string text = path.generic_u8string();
            return string(text.begin(), text.end());
        }

        string lower(string text)
        {
            for (char& c : text)
            {
                c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            }
            return text;
        }

        string trim(const string& text)
        {
            const size_t first = text.find_first_not_of(" \t\r\n");
            if (first == string::npos)
            {
                return {};
            }
            return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        }

        bool is_music(const filesystem::path& path)
        {
            const string extension = lower(to_text(path.extension()));
#ifdef _WIN32
            static const char* known[] = { ".mp3", ".wav", ".flac", ".m4a", ".aac", ".wma" };
#else
            static const char* known[] = { ".mp3" };
#endif
            return any_of(begin(known), end(known), [&](const char* e) { return extension == e; });
        }

        uint64_t hash_text(const string& text, uint64_t seed)
        {
            uint64_t h = 1469598103934665603ull ^ seed;
            for (const char c : text)
            {
                h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
            }
            return h ^ (h >> 29);
        }

        // a new running order every session, and new files slot in without reshuffling the rest
        uint64_t session_seed()
        {
            static const uint64_t seed = static_cast<uint64_t>(chrono::system_clock::now().time_since_epoch().count());
            return seed;
        }

        string host_name(const string& url)
        {
            const size_t start = url.find("://");
            string host        = start == string::npos ? url : url.substr(start + 3);
            host               = host.substr(0, host.find_first_of("/:?#"));
            return host.rfind("www.", 0) == 0 ? host.substr(4) : host;
        }

        //= decoded audio on its way to the speakers ==================================================

        // one writer, one reader, stereo frames at the device rate
        class Ring
        {
        public:
            void Allocate(size_t frames)
            {
                m_data.assign(frames * 2, 0.0f);
                m_frames = frames;
            }

            size_t Filled() const { return m_write.load(memory_order_acquire) - m_read.load(memory_order_acquire); }
            size_t Free() const   { return m_frames - Filled(); }

            void Write(const float* data, size_t frames)
            {
                const size_t at = m_write.load(memory_order_relaxed);
                for (size_t i = 0; i < frames; ++i)
                {
                    const size_t slot  = ((at + i) % m_frames) * 2;
                    m_data[slot]     = data[i * 2];
                    m_data[slot + 1] = data[i * 2 + 1];
                }
                m_write.store(at + frames, memory_order_release);
            }

            size_t Read(float* data, size_t frames)
            {
                const size_t at    = m_read.load(memory_order_relaxed);
                const size_t count = min(frames, m_write.load(memory_order_acquire) - at);
                for (size_t i = 0; i < count; ++i)
                {
                    const size_t slot = ((at + i) % m_frames) * 2;
                    data[i * 2]     = m_data[slot];
                    data[i * 2 + 1] = m_data[slot + 1];
                }
                m_read.store(at + count, memory_order_release);
                return count;
            }

        private:
            vector<float> m_data;
            size_t m_frames = 0;
            atomic<size_t> m_write{ 0 };
            atomic<size_t> m_read{ 0 };
        };

        // where a folder station was when the dial left it
        struct Bookmark
        {
            string track;
            float position = 0.0f;
            clock::time_point when;
        };

        // one visit to a station. it owns its thread's data, so a stream that hangs while it connects
        // is simply left behind
        struct Program
        {
            Station station;
            Ring ring;
            int rate = 48000;
            size_t cushion = 0; // frames to gather before the first note
            atomic<bool> cancel{ false };
            atomic<bool> skip{ false };
            atomic<bool> done{ false };
            atomic<bool> failed{ false };
            atomic<bool> ready{ false };
            atomic<float> position{ 0.0f };
            atomic<float> duration{ 0.0f };
            Bookmark resume;
            bool has_resume = false;

            mutex text_mutex;
            string track, title, artist, name;

            void SetText(const string& new_track, const string& new_title, const string& new_artist)
            {
                lock_guard lock(text_mutex);
                track  = new_track;
                title  = new_title;
                artist = new_artist;
            }
        };

        //= decoders ==================================================================================

        class Decoder
        {
        public:
            virtual ~Decoder() = default;
            // interleaved floats in the source's own format, empty at the end or on an error
            virtual bool Read(vector<float>& out, int& channels, int& rate) = 0;
            virtual void Seek(float seconds) {}
            virtual float Duration() const { return 0.0f; }
        };

        class Mp3File : public Decoder
        {
        public:
            explicit Mp3File(const string& path)
            {
#ifdef _WIN32
                m_open = drmp3_init_file_w(&m_mp3, to_path(path).c_str(), nullptr);
#else
                m_open = drmp3_init_file(&m_mp3, path.c_str(), nullptr);
#endif
                if (m_open)
                {
                    m_frames = drmp3_get_pcm_frame_count(&m_mp3);
                }
            }

            ~Mp3File() override
            {
                if (m_open)
                {
                    drmp3_uninit(&m_mp3);
                }
            }

            bool IsOpen() const { return m_open && m_frames > 0; }

            bool Read(vector<float>& out, int& channels, int& rate) override
            {
                channels = static_cast<int>(m_mp3.channels);
                rate     = static_cast<int>(m_mp3.sampleRate);
                out.resize(2048 * static_cast<size_t>(channels));
                const drmp3_uint64 frames = drmp3_read_pcm_frames_f32(&m_mp3, 2048, out.data());
                out.resize(static_cast<size_t>(frames) * channels);
                return frames > 0;
            }

            void Seek(float seconds) override
            {
                drmp3_seek_to_pcm_frame(&m_mp3, static_cast<drmp3_uint64>(max(seconds, 0.0f) * m_mp3.sampleRate));
            }

            float Duration() const override { return static_cast<float>(static_cast<double>(m_frames) / m_mp3.sampleRate); }

        private:
            drmp3 m_mp3           = {};
            bool m_open           = false;
            drmp3_uint64 m_frames = 0;
        };

#ifdef _WIN32
        using Microsoft::WRL::ComPtr;

        class MediaDecoder : public Decoder
        {
        public:
            explicit MediaDecoder(const wstring& url)
            {
                using namespace Video::media;
                check(MFCreateSourceReaderFromURL(url.c_str(), nullptr, &m_reader));
                m_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
                check(m_reader->SetStreamSelection(stream, TRUE));
                check(m_reader->SetCurrentMediaType(stream, nullptr, media_type(MFMediaType_Audio, MFAudioFormat_Float).Get()));
                ReadFormat();
                PROPVARIANT duration = {};
                if (SUCCEEDED(m_reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &duration)))
                {
                    m_duration = static_cast<float>(static_cast<double>(duration.uhVal.QuadPart) / 1e7);
                    PropVariantClear(&duration);
                }
            }

            bool Read(vector<float>& out, int& channels, int& rate) override
            {
                using namespace Video::media;
                for (;;)
                {
                    DWORD flags   = 0;
                    LONGLONG time = 0;
                    ComPtr<IMFSample> sample;
                    check(m_reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample));
                    if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))
                    {
                        return false;
                    }
                    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)
                    {
                        ReadFormat();
                    }
                    if (!sample)
                    {
                        continue;
                    }
                    ComPtr<IMFMediaBuffer> buffer;
                    check(sample->ConvertToContiguousBuffer(&buffer));
                    BYTE* data = nullptr;
                    DWORD size = 0;
                    check(buffer->Lock(&data, nullptr, &size));
                    out.resize(size / sizeof(float));
                    memcpy(out.data(), data, out.size() * sizeof(float));
                    buffer->Unlock();
                    channels = m_channels;
                    rate     = m_rate;
                    return true;
                }
            }

            void Seek(float seconds) override
            {
                PROPVARIANT value   = {};
                value.vt            = VT_I8;
                value.hVal.QuadPart = static_cast<LONGLONG>(max(seconds, 0.0f) * 1e7);
                m_reader->SetCurrentPosition(GUID_NULL, value);
            }

            float Duration() const override { return m_duration; }

        private:
            static constexpr DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);

            void ReadFormat()
            {
                using namespace Video::media;
                ComPtr<IMFMediaType> type;
                check(m_reader->GetCurrentMediaType(stream, &type));
                UINT32 channels = 0, rate = 0;
                check(type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels));
                check(type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate));
                m_channels = static_cast<int>(channels);
                m_rate     = static_cast<int>(rate);
            }

            ComPtr<IMFSourceReader> m_reader;
            int m_channels   = 2;
            int m_rate       = 48000;
            float m_duration = 0.0f;
        };

        struct HttpHandle
        {
            HINTERNET handle = nullptr;
            HttpHandle(HINTERNET h = nullptr) : handle(h) {}
            HttpHandle(const HttpHandle&) = delete;
            HttpHandle& operator=(const HttpHandle&) = delete;
            ~HttpHandle() { Close(); }
            void Close()
            {
                if (handle)
                {
                    WinHttpCloseHandle(handle);
                }
                handle = nullptr;
            }
            void Reset(HINTERNET h)
            {
                Close();
                handle = h;
            }
        };

        // a plain GET that keeps the headers a radio stream puts its name and song titles in
        class HttpStream
        {
        public:
            bool Open(const string& url)
            {
                const wstring wide = to_path(url).wstring();
                URL_COMPONENTS parts    = { sizeof(URL_COMPONENTS) };
                parts.dwHostNameLength  = static_cast<DWORD>(-1);
                parts.dwUrlPathLength   = static_cast<DWORD>(-1);
                parts.dwExtraInfoLength = static_cast<DWORD>(-1);
                if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts))
                {
                    return false;
                }
                const wstring host(parts.lpszHostName, parts.dwHostNameLength);
                wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
                path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
                if (path.empty())
                {
                    path = L"/";
                }

                m_session.Reset(WinHttpOpen(L"SpartanRadio/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
                if (!m_session.handle)
                {
                    return false;
                }
                WinHttpSetTimeouts(m_session.handle, 5000, 5000, 5000, 8000);
                m_connection.Reset(WinHttpConnect(m_session.handle, host.c_str(), parts.nPort, 0));
                if (!m_connection.handle)
                {
                    return false;
                }
                const DWORD secure = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
                m_request.Reset(WinHttpOpenRequest(m_connection.handle, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure));
                if (!m_request.handle ||
                    !WinHttpSendRequest(m_request.handle, L"Icy-MetaData: 1\r\n", static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                    !WinHttpReceiveResponse(m_request.handle, nullptr))
                {
                    return false;
                }
                DWORD status = 0, size = sizeof(status);
                WinHttpQueryHeaders(m_request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
                if (status != 200)
                {
                    return false;
                }
                type           = lower(Header(L"Content-Type"));
                name           = trim(Header(L"icy-name"));
                m_interval     = static_cast<size_t>(strtoul(Header(L"icy-metaint").c_str(), nullptr, 10));
                m_until_titles = m_interval;
                return true;
            }

            // audio bytes only, the titles woven between them are taken out
            size_t Read(void* out, size_t bytes)
            {
                size_t total = 0;
                while (total < bytes)
                {
                    if (m_interval && m_until_titles == 0)
                    {
                        if (!ReadTitles())
                        {
                            break;
                        }
                        m_until_titles = m_interval;
                    }
                    const size_t want = m_interval ? min(bytes - total, m_until_titles) : bytes - total;
                    DWORD got = 0;
                    if (!WinHttpReadData(m_request.handle, static_cast<uint8_t*>(out) + total, static_cast<DWORD>(want), &got) || got == 0)
                    {
                        break;
                    }
                    total += got;
                    if (m_interval)
                    {
                        m_until_titles -= got;
                    }
                }
                return total;
            }

            string type, name, title;
            bool title_changed = false;

        private:
            string Header(const wchar_t* header)
            {
                wchar_t text[512] = {};
                DWORD size        = sizeof(text) - sizeof(wchar_t);
                if (!WinHttpQueryHeaders(m_request.handle, WINHTTP_QUERY_CUSTOM, header, text, &size, WINHTTP_NO_HEADER_INDEX))
                {
                    return {};
                }
                return to_text(filesystem::path(text));
            }

            bool ReadExactly(uint8_t* out, size_t bytes)
            {
                while (bytes > 0)
                {
                    DWORD got = 0;
                    if (!WinHttpReadData(m_request.handle, out, static_cast<DWORD>(bytes), &got) || got == 0)
                    {
                        return false;
                    }
                    out   += got;
                    bytes -= got;
                }
                return true;
            }

            bool ReadTitles()
            {
                uint8_t blocks = 0;
                if (!ReadExactly(&blocks, 1))
                {
                    return false;
                }
                if (blocks == 0)
                {
                    return true;
                }
                string text(static_cast<size_t>(blocks) * 16, '\0');
                if (!ReadExactly(reinterpret_cast<uint8_t*>(text.data()), text.size()))
                {
                    return false;
                }
                const string tag   = "StreamTitle='";
                const size_t start = text.find(tag);
                const size_t end   = start == string::npos ? string::npos : text.find("';", start);
                if (end != string::npos)
                {
                    title         = trim(text.substr(start + tag.size(), end - start - tag.size()));
                    title_changed = true;
                }
                return true;
            }

            HttpHandle m_session, m_connection, m_request;
            size_t m_interval     = 0;
            size_t m_until_titles = 0;
        };

        class Mp3Stream : public Decoder
        {
        public:
            Mp3Stream(unique_ptr<HttpStream> http, const atomic<bool>& cancel) : m_http(move(http)), m_cancel(cancel)
            {
                m_open = drmp3_init(&m_mp3, [](void* self, void* out, size_t bytes) -> size_t
                {
                    Mp3Stream& s = *static_cast<Mp3Stream*>(self);
                    return s.m_cancel ? 0 : s.m_http->Read(out, bytes);
                }, nullptr, nullptr, nullptr, this, nullptr);
            }

            ~Mp3Stream() override
            {
                if (m_open)
                {
                    drmp3_uninit(&m_mp3);
                }
            }

            bool IsOpen() const { return m_open; }
            HttpStream& Http()  { return *m_http; }

            bool Read(vector<float>& out, int& channels, int& rate) override
            {
                channels = static_cast<int>(m_mp3.channels);
                rate     = static_cast<int>(m_mp3.sampleRate);
                out.resize(1152 * static_cast<size_t>(max(channels, 1)));
                const drmp3_uint64 frames = drmp3_read_pcm_frames_f32(&m_mp3, 1152, out.data());
                out.resize(static_cast<size_t>(frames) * channels);
                return frames > 0;
            }

        private:
            unique_ptr<HttpStream> m_http;
            const atomic<bool>& m_cancel;
            drmp3 m_mp3 = {};
            bool m_open = false;
        };

        // artist and title as the file carries them
        void read_tags(const string& path, string& title, string& artist)
        {
            static const PROPERTYKEY key_title  = { { 0xF29F85E0, 0x4FF9, 0x1068, { 0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9 } }, 2 };
            static const PROPERTYKEY key_artist = { { 0x56A3372E, 0xCE9C, 0x11D2, { 0x9F, 0x0E, 0x00, 0x60, 0x97, 0xC6, 0x86, 0xF6 } }, 2 };
            ComPtr<IPropertyStore> store;
            const wstring wide = to_path(path).make_preferred().wstring();
            if (FAILED(SHGetPropertyStoreFromParsingName(wide.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))))
            {
                return;
            }
            const auto read = [&](const PROPERTYKEY& key, string& out)
            {
                PROPVARIANT value = {};
                if (SUCCEEDED(store->GetValue(key, &value)))
                {
                    const wchar_t* text = nullptr;
                    if (value.vt == VT_LPWSTR)
                    {
                        text = value.pwszVal;
                    }
                    else if (value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems > 0)
                    {
                        text = value.calpwstr.pElems[0];
                    }
                    if (text && *text)
                    {
                        const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
                        out.assign(static_cast<size_t>(max(size - 1, 0)), '\0');
                        WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
                    }
                    PropVariantClear(&value);
                }
            };
            read(key_title, title);
            read(key_artist, artist);
        }
#endif

        void split_title(const string& text, string& title, string& artist)
        {
            const size_t dash = text.find(" - ");
            title  = dash == string::npos ? text : trim(text.substr(dash + 3));
            artist = dash == string::npos ? string() : trim(text.substr(0, dash));
        }

        void describe(const string& path, string& title, string& artist)
        {
#ifdef _WIN32
            read_tags(path, title, artist);
#endif
            if (title.empty())
            {
                string name = to_text(to_path(path).stem());
                replace(name.begin(), name.end(), '_', ' ');
                string from_name;
                split_title(name, title, from_name);
                if (artist.empty())
                {
                    artist = from_name;
                }
            }
        }

        unique_ptr<Decoder> open_file(const string& path)
        {
            if (lower(to_text(to_path(path).extension())) == ".mp3")
            {
                auto mp3 = make_unique<Mp3File>(path);
                if (mp3->IsOpen())
                {
                    return mp3;
                }
            }
#ifdef _WIN32
            try
            {
                return make_unique<MediaDecoder>(to_path(path).make_preferred().wstring());
            }
            catch (HRESULT)
            {
            }
#endif
            return nullptr;
        }

        //= the thread behind a program ===============================================================

        class Pump
        {
        public:
            explicit Pump(Program& program) : m_program(program) {}

            ~Pump()
            {
                if (m_convert)
                {
                    SDL_DestroyAudioStream(m_convert);
                }
            }

            // decodes until the source ends, false when nothing at all came out of it
            bool Run(Decoder& decoder, float start, const function<void()>& watch)
            {
                vector<float> samples;
                bool heard        = false;
                double played     = start;
                m_program.duration = decoder.Duration();
                m_program.skip     = false;
                while (!m_program.cancel && !m_program.skip)
                {
                    int channels = 0, rate = 0;
                    if (!decoder.Read(samples, channels, rate) || channels < 1 || rate < 1000)
                    {
                        break;
                    }
                    if (!Convert(samples, channels, rate))
                    {
                        break;
                    }
                    heard   = true;
                    played += static_cast<double>(samples.size() / channels) / rate;
                    m_program.position = static_cast<float>(max(0.0, played - static_cast<double>(m_program.ring.Filled()) / m_program.rate));
                    if (watch)
                    {
                        watch();
                    }
                }
                return heard;
            }

        private:
            bool Convert(const vector<float>& samples, int channels, int rate)
            {
                if (!m_convert || channels != m_channels || rate != m_rate)
                {
                    if (m_convert)
                    {
                        SDL_DestroyAudioStream(m_convert);
                    }
                    const SDL_AudioSpec from = { SDL_AUDIO_F32, channels, rate };
                    const SDL_AudioSpec to   = { SDL_AUDIO_F32, 2, m_program.rate };
                    m_convert  = SDL_CreateAudioStream(&from, &to);
                    m_channels = channels;
                    m_rate     = rate;
                    if (!m_convert)
                    {
                        return false;
                    }
                }
                SDL_PutAudioStreamData(m_convert, samples.data(), static_cast<int>(samples.size() * sizeof(float)));
                for (;;)
                {
                    const int bytes = SDL_GetAudioStreamData(m_convert, m_block, sizeof(m_block));
                    if (bytes <= 0)
                    {
                        return true;
                    }
                    const size_t frames = static_cast<size_t>(bytes) / (2 * sizeof(float));
                    while (m_program.ring.Free() < frames)
                    {
                        if (m_program.cancel || m_program.skip)
                        {
                            return false;
                        }
                        this_thread::sleep_for(chrono::milliseconds(8));
                    }
                    m_program.ring.Write(m_block, frames);
                    if (!m_program.ready && m_program.ring.Filled() >= m_program.cushion)
                    {
                        m_program.failed = false;
                        m_program.ready  = true;
                    }
                }
            }

            Program& m_program;
            SDL_AudioStream* m_convert = nullptr;
            int m_channels = 0;
            int m_rate     = 0;
            float m_block[2048] = {};
        };

        void run_folder(Program& program)
        {
            const vector<string>& tracks = program.station.tracks;
            size_t index = 0;
            float start  = -1.0f;
            if (program.has_resume)
            {
                const auto it = find(tracks.begin(), tracks.end(), program.resume.track);
                index = it == tracks.end() ? 0 : static_cast<size_t>(it - tracks.begin());
                start = program.resume.position + chrono::duration<float>(clock::now() - program.resume.when).count();
            }

            Pump pump(program);
            size_t failures = 0;
            while (!program.cancel && failures < tracks.size())
            {
                const string& path = tracks[index];
                unique_ptr<Decoder> decoder = open_file(path);
                if (!decoder)
                {
                    SP_LOG_WARNING("The radio could not open '%s'", path.c_str());
                    ++failures;
                    index = (index + 1) % tracks.size();
                    continue;
                }

                const float length = decoder->Duration();
                if (start < 0.0f)
                {
                    // the station was on the air before anyone listened
                    start = length * (0.08f + 0.4f * static_cast<float>(hash_text(path, session_seed() + 7) % 1000) / 1000.0f);
                }
                if (length > 0.0f && start >= length - 1.0f)
                {
                    // whole songs went by while the dial was elsewhere
                    start -= length;
                    index  = (index + 1) % tracks.size();
                    if (start > 36000.0f)
                    {
                        start = 0.0f;
                    }
                    continue;
                }

                string title, artist;
                describe(path, title, artist);
                program.SetText(path, title, artist);
                if (start > 0.05f)
                {
                    decoder->Seek(start);
                }
                failures = pump.Run(*decoder, start, nullptr) ? 0 : failures + 1;
                start    = 0.0f;
                index    = (index + 1) % tracks.size();
            }
        }

#ifdef _WIN32
        // the first link of a .pls or .m3u
        string first_link(HttpStream& http)
        {
            string text(65536, '\0');
            text.resize(http.Read(text.data(), text.size()));
            const size_t at = min(text.find("http://"), text.find("https://"));
            return at == string::npos ? string() : text.substr(at, text.find_first_of("\r\n \t\"", at) - at);
        }

        // true when some of it was heard
        bool run_stream_once(Program& program, Pump& pump)
        {
            string url = program.station.url;
            for (int hop = 0; hop < 3 && !program.cancel; ++hop)
            {
                auto http = make_unique<HttpStream>();
                if (!http->Open(url))
                {
                    break; // old servers answer in a dialect only the media reader knows
                }
                if (!http->name.empty())
                {
                    lock_guard lock(program.text_mutex);
                    program.name = http->name;
                }
                const bool hls      = http->type.find("mpegurl") != string::npos && lower(url).find(".m3u8") != string::npos;
                const bool playlist = http->type.find("scpls") != string::npos || http->type.find("mpegurl") != string::npos;
                if (playlist && !hls)
                {
                    const string next = first_link(*http);
                    if (next.empty())
                    {
                        return false;
                    }
                    url = next;
                    continue;
                }
                if (http->type.find("audio/mpeg") != string::npos || http->type.find("audio/mp3") != string::npos)
                {
                    Mp3Stream decoder(move(http), program.cancel);
                    if (!decoder.IsOpen())
                    {
                        return false;
                    }
                    return pump.Run(decoder, 0.0f, [&]
                    {
                        HttpStream& stream = decoder.Http();
                        if (stream.title_changed)
                        {
                            stream.title_changed = false;
                            string title, artist;
                            split_title(stream.title, title, artist);
                            program.SetText("", title, artist);
                        }
                    });
                }
                break;
            }
            if (program.cancel)
            {
                return false;
            }
            MediaDecoder decoder(to_path(url).wstring());
            return pump.Run(decoder, 0.0f, nullptr);
        }
#endif

        void run_stream(Program& program)
        {
#ifdef _WIN32
            Pump pump(program);
            while (!program.cancel)
            {
                try
                {
                    run_stream_once(program, pump);
                }
                catch (HRESULT)
                {
                }
                // keep listening for it to come back
                program.failed = true;
                program.ready  = false;
                for (int i = 0; i < 50 && !program.cancel; ++i)
                {
                    this_thread::sleep_for(chrono::milliseconds(100));
                }
            }
#endif
        }

        void run_program(const shared_ptr<Program>& program)
        {
            try
            {
#ifdef _WIN32
                Video::media::MediaSession session;
#endif
                if (program->station.url.empty())
                {
                    run_folder(*program);
                }
                else
                {
                    run_stream(*program);
                }
            }
            catch (const exception& error)
            {
                SP_LOG_WARNING("Radio: %s", error.what());
            }
#ifdef _WIN32
            catch (HRESULT error)
            {
                SP_LOG_WARNING("Radio: media error 0x%08x", static_cast<unsigned>(error));
            }
#endif
            program->failed = true;
            program->done   = true;
        }

        //= the receiver ==============================================================================

        // what the audio thread carries from one block to the next
        struct Mixer
        {
            float program_gain = 0.0f;
            float noise_gain   = 0.0f;
            float level        = 0.0f;
            float volume       = 0.0f;
            float openness     = 1.0f;
            uint32_t seed      = 0x9e3779b9u;
            float hiss_low     = 0.0f;
            float hiss_high    = 0.0f;
            float crackle      = 0.0f;
            float whistle      = 0.0f;
            float sweep        = 0.0f;
            float drift        = 0.0f;
            float low[2]       = {};
            float bass[2]      = {};
            float outside[2]   = {};
            float block[1024]  = {};
        };

        struct Receiver
        {
            uint64_t source_entity = 0; // looked up when needed, the world can remove it at any time
            mutex swap_mutex; // the audio thread only ever tries it
            shared_ptr<Program> program;
            vector<pair<thread, shared_ptr<Program>>> threads;
            unordered_map<string, Bookmark> bookmarks;
            atomic<bool> powered{ false };
            atomic<float> volume{ 0.5f };
            atomic<float> openness{ 1.0f };
            atomic<float> level{ 0.0f };
            atomic<float> noise{ 0.0f };
            atomic<uint32_t> tunes{ 0 };
            uint32_t tunes_heard = 0;     // audio thread
            float burst          = 0.0f;  // audio thread, seconds of static left from the last turn of the dial
            Mixer mixer;                  // audio thread
        };

        Receiver& receiver()
        {
            static Receiver instance;
            return instance;
        }

        float white(uint32_t& seed)
        {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            return static_cast<float>(static_cast<int32_t>(seed)) * (1.0f / 2147483648.0f);
        }

        // audio thread
        void render(float* out, int frames)
        {
            Receiver& r = receiver();
            Mixer& m    = r.mixer;
            const float rate = static_cast<float>(AudioSource::GetDeviceSampleRate());
            const float dt   = 1.0f / rate;

            const uint32_t tunes = r.tunes.load(memory_order_acquire);
            if (tunes != r.tunes_heard)
            {
                r.tunes_heard  = tunes;
                r.burst        = 0.42f;
                m.program_gain = 0.0f; // the old station is gone the moment the dial moves
                m.sweep        = 0.0f;
            }

            const bool powered        = r.powered.load(memory_order_relaxed);
            const float volume_target = r.volume.load(memory_order_relaxed);
            const float open_target   = r.openness.load(memory_order_relaxed);
            const float slow          = 1.0f - expf(-dt / 0.02f);
            const float fade_in       = 1.0f - expf(-dt / 0.11f);
            const float fade_out      = 1.0f - expf(-dt / 0.015f);
            const float low_a         = 1.0f - expf(-6.2831853f * 9500.0f * dt);
            const float bass_a        = 1.0f - expf(-6.2831853f * 70.0f * dt);
            const float hiss_a        = 1.0f - expf(-6.2831853f * 5200.0f * dt);
            const float hiss_b        = 1.0f - expf(-6.2831853f * 420.0f * dt);
            float loudest = 0.0f;

            for (int done = 0; done < frames;)
            {
                const int count = min(frames - done, 512);
                size_t got      = 0;
                bool playing    = false;
                bool failed     = false;
                {
                    unique_lock lock(r.swap_mutex, try_to_lock);
                    if (lock.owns_lock() && r.program)
                    {
                        failed = r.program->failed.load(memory_order_relaxed) && !r.program->ready;
                        if (r.program->ready && r.burst <= 0.12f)
                        {
                            got     = r.program->ring.Read(m.block, static_cast<size_t>(count));
                            playing = got > 0;
                        }
                    }
                }
                fill(m.block + got * 2, m.block + count * 2, 0.0f);

                for (int i = 0; i < count; ++i)
                {
                    r.burst = max(0.0f, r.burst - dt);
                    const float program_target = powered && playing ? 1.0f : 0.0f;
                    // loud while the dial moves, then a quiet hiss until the station comes in
                    const float noise_target = !powered ? 0.0f : r.burst > 0.12f ? 1.0f : playing ? 0.0f : failed ? 0.42f : 0.5f;
                    m.program_gain += (program_target - m.program_gain) * (program_target > m.program_gain ? fade_in : fade_out);
                    m.noise_gain   += (noise_target - m.noise_gain) * (noise_target > m.noise_gain ? slow : fade_in);
                    m.volume       += (volume_target - m.volume) * slow;
                    m.openness     += (open_target - m.openness) * slow * 0.2f;

                    float noise = 0.0f;
                    if (m.noise_gain > 0.0005f)
                    {
                        // band limited hiss that breathes, crackles, and the whistle of a carrier going by
                        const float n = white(m.seed);
                        m.hiss_high += (n - m.hiss_high) * hiss_a;
                        m.hiss_low  += (m.hiss_high - m.hiss_low) * hiss_b;
                        m.drift     += dt;
                        const float breath = 0.78f + 0.14f * sinf(m.drift * 7.3f) + 0.08f * sinf(m.drift * 17.9f);
                        if (white(m.seed) > 0.99982f)
                        {
                            m.crackle = 0.9f * white(m.seed);
                        }
                        m.crackle *= 1.0f - 900.0f * dt;
                        m.sweep   += dt;
                        const float pitch = 420.0f + 2600.0f * fabsf(m.sweep - 0.19f) / 0.23f;
                        m.whistle += 6.2831853f * pitch * dt;
                        if (m.whistle > 6.2831853f)
                        {
                            m.whistle -= 6.2831853f;
                        }
                        const float carrier = r.burst > 0.0f ? 0.055f * sinf(m.whistle) * min(1.0f, r.burst * 6.0f) : 0.0f;
                        noise = ((m.hiss_high - m.hiss_low) * 0.42f * breath + m.crackle * 0.5f + carrier) * m.noise_gain;
                    }

                    // small speakers in a door: no deep bass, no air on top, and they fold up gently when pushed
                    const float loud = m.volume * m.volume * 1.55f;
                    for (int c = 0; c < 2; ++c)
                    {
                        float s = m.block[i * 2 + c] * m.program_gain + noise * 0.6f;
                        m.low[c]  += (s - m.low[c]) * low_a;
                        m.bass[c] += (m.low[c] - m.bass[c]) * bass_a;
                        s = (m.low[c] - m.bass[c] * 0.75f) * loud;
                        s = s / (1.0f + 0.32f * fabsf(s));
                        // outside, a closed car lets the thump through and little else
                        const float cutoff = 260.0f + 9000.0f * m.openness * m.openness;
                        const float a      = min(1.0f, 6.2831853f * cutoff * dt / (1.0f + 6.2831853f * cutoff * dt));
                        m.outside[c] += (s - m.outside[c]) * a;
                        const float heard = (m.outside[c] + (s - m.outside[c]) * m.openness) * (0.45f + 0.55f * m.openness);
                        out[(done + i) * 2 + c] = heard;
                        loudest = max(loudest, fabsf(m.block[i * 2 + c]) * m.program_gain);
                    }
                }
                done += count;
            }

            const float fall = expf(-static_cast<float>(frames) * dt / 0.16f);
            m.level = max(loudest, m.level * fall);
            r.level.store(m.level, memory_order_relaxed);
            r.noise.store(m.noise_gain, memory_order_relaxed);
        }

        void collect_threads(Receiver& r)
        {
            for (size_t i = 0; i < r.threads.size();)
            {
                if (r.threads[i].second->done)
                {
                    r.threads[i].first.join();
                    r.threads[i] = move(r.threads.back());
                    r.threads.pop_back();
                }
                else
                {
                    ++i;
                }
            }
        }

        // the old program leaves the air, its thread finishes in its own time
        void drop_program(Receiver& r, shared_ptr<Program> next)
        {
            shared_ptr<Program> old;
            {
                lock_guard lock(r.swap_mutex);
                old       = move(r.program);
                r.program = move(next);
            }
            if (old)
            {
                if (old->station.url.empty() && old->ready)
                {
                    lock_guard lock(old->text_mutex);
                    if (!old->track.empty())
                    {
                        r.bookmarks[old->station.id] = { old->track, old->position, clock::now() };
                    }
                }
                old->cancel = true;
            }
            collect_threads(r);
        }

        void add_playlist(const filesystem::path& file, vector<Station>& stations)
        {
            ifstream stream(file);
            string line, name;
            while (getline(stream, line))
            {
                line = trim(line);
                if (line.rfind("\xEF\xBB\xBF", 0) == 0)
                {
                    line.erase(0, 3);
                }
                if (line.rfind("#EXTINF", 0) == 0)
                {
                    const size_t comma = line.find(',');
                    name = comma == string::npos ? string() : trim(line.substr(comma + 1));
                    continue;
                }
                if (line.empty() || line[0] == '#' || !IsLink(line))
                {
                    continue;
                }
                const bool known = any_of(stations.begin(), stations.end(), [&](const Station& s) { return s.url == line; });
                if (!known)
                {
                    stations.push_back({ "link:" + line, name.empty() ? host_name(line) : name, line, {} });
                }
                name.clear();
            }
        }
    }

    bool IsLink(const string& text)
    {
        const string link = lower(text);
        const bool web    = link.rfind("http://", 0) == 0 || link.rfind("https://", 0) == 0;
        return web && text.size() < 2048 && text.find_first_of(" \t\r\n\"<>") == string::npos && !host_name(text).empty();
    }

    vector<Station> Scan(const string& folder)
    {
        vector<Station> stations;
        error_code error;
        const filesystem::path root = to_path(folder);
        vector<filesystem::path> folders, playlists;
        for (filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
        {
            error_code ignored;
            if (it->is_directory(ignored))
            {
                folders.push_back(it->path());
            }
            else if (const string extension = lower(to_text(it->path().extension())); extension == ".m3u" || extension == ".m3u8")
            {
                playlists.push_back(it->path());
            }
        }
        sort(folders.begin(), folders.end());
        sort(playlists.begin(), playlists.end());

        const auto gather = [&](const filesystem::path& path, bool deep, vector<string>& tracks)
        {
            error_code failed;
            if (deep)
            {
                for (filesystem::recursive_directory_iterator it(path, filesystem::directory_options::skip_permission_denied, failed), end; !failed && it != end; it.increment(failed))
                {
                    if (is_music(it->path()))
                    {
                        tracks.push_back(to_text(it->path()));
                    }
                }
            }
            else
            {
                for (filesystem::directory_iterator it(path, failed), end; !failed && it != end; it.increment(failed))
                {
                    if (is_music(it->path()))
                    {
                        tracks.push_back(to_text(it->path()));
                    }
                }
            }
            sort(tracks.begin(), tracks.end(), [](const string& a, const string& b) { return hash_text(a, session_seed()) < hash_text(b, session_seed()); });
        };

        // songs dropped straight into the folder are a station too
        Station loose = { "folder:", "My Music", "", {} };
        gather(root, false, loose.tracks);
        if (!loose.tracks.empty())
        {
            stations.push_back(move(loose));
        }
        for (const filesystem::path& path : folders)
        {
            Station station = { "folder:" + to_text(path.filename()), to_text(path.filename()), "", {} };
            gather(path, true, station.tracks);
            if (!station.tracks.empty())
            {
                stations.push_back(move(station));
            }
        }
        for (const filesystem::path& path : playlists)
        {
            add_playlist(path, stations);
        }
        return stations;
    }

    void Attach(AudioSource* source)
    {
        Receiver& r       = receiver();
        const uint64_t id = source ? source->GetEntity()->GetObjectId() : 0;
        if (id != 0 && r.source_entity == id && source->IsSynthesisMode())
        {
            return;
        }
        Detach();
        if (!source)
        {
            return;
        }
        r.source_entity = id;
        source->SetPlayOnStart(false);
        source->SetSynthesisMode(true, render);
        source->StartSynthesis();
    }

    void Detach()
    {
        Receiver& r = receiver();
        if (Entity* entity = r.source_entity ? World::GetEntityById(r.source_entity) : nullptr)
        {
            if (AudioSource* source = entity->GetComponent<AudioSource>())
            {
                // clears the callback, no render runs once this returns
                source->SetSynthesisMode(false);
            }
        }
        r.source_entity = 0;
        Off();
    }

    void Tune(const Station& station)
    {
        Receiver& r = receiver();
        auto program       = make_shared<Program>();
        program->station   = station;
        program->rate      = AudioSource::GetDeviceSampleRate();
        const bool live    = !station.url.empty();
        program->cushion   = static_cast<size_t>(static_cast<float>(program->rate) * (live ? 1.2f : 0.15f));
        program->ring.Allocate(static_cast<size_t>(program->rate) * (live ? 6 : 1));

        drop_program(r, program); // files the bookmark of the station being left
        if (const auto it = r.bookmarks.find(station.id); !live && it != r.bookmarks.end())
        {
            program->resume     = it->second;
            program->has_resume = true;
        }
        r.powered = true;
        r.tunes.fetch_add(1, memory_order_release);
        r.threads.emplace_back(thread(run_program, program), program);
    }

    void Off()
    {
        Receiver& r = receiver();
        r.powered   = false;
        drop_program(r, nullptr);
    }

    void Skip()
    {
        Receiver& r = receiver();
        if (r.program && r.program->station.url.empty())
        {
            r.program->skip = true;
        }
    }

    void SetVolume(float volume)
    {
        receiver().volume = isfinite(volume) ? clamp(volume, 0.0f, 1.0f) : 0.0f;
    }

    void SetOpenness(float openness)
    {
        receiver().openness = isfinite(openness) ? clamp(openness, 0.0f, 1.0f) : 1.0f;
    }

    Status GetStatus()
    {
        Receiver& r = receiver();
        collect_threads(r);
        Status status;
        // only the main thread replaces the program, so it can read it without the lock
        const shared_ptr<Program> program = r.program;
        if (!program || !r.powered)
        {
            return status;
        }
        status.state    = program->ready ? State::Playing : program->failed ? State::NoSignal : State::Tuning;
        status.position = program->position;
        status.duration = program->duration;
        status.level    = clamp(r.level.load(memory_order_relaxed), 0.0f, 1.0f);
        status.noise    = clamp(r.noise.load(memory_order_relaxed), 0.0f, 1.0f);
        lock_guard lock(program->text_mutex);
        status.station = program->name;
        status.title   = program->title;
        status.artist  = program->artist;
        return status;
    }

    bool AddLink(const string& folder, const string& text)
    {
        const string url = trim(text);
        if (!IsLink(url))
        {
            return false;
        }
        const vector<Station> stations = Scan(folder);
        if (any_of(stations.begin(), stations.end(), [&](const Station& s) { return s.url == url; }))
        {
            return false;
        }
        const filesystem::path file = to_path(folder) / playlist_name;
        error_code error;
        const bool fresh = !filesystem::exists(file, error);
        ofstream stream(file, ios::app | ios::binary);
        if (fresh)
        {
            stream << "#EXTM3U\n";
        }
        stream << "\n#EXTINF:-1," << host_name(url) << "\n" << url << "\n";
        return static_cast<bool>(stream.flush());
    }

    bool RemoveLink(const string& folder, const string& url)
    {
        const filesystem::path file = to_path(folder) / playlist_name;
        ifstream stream(file);
        if (!stream)
        {
            return false;
        }
        vector<string> lines;
        bool removed = false;
        for (string line; getline(stream, line);)
        {
            if (trim(line) == url)
            {
                removed = true;
                if (!lines.empty() && lines.back().rfind("#EXTINF", 0) == 0)
                {
                    lines.pop_back();
                }
                continue;
            }
            lines.push_back(line);
        }
        stream.close();
        if (removed)
        {
            ofstream output(file, ios::trunc | ios::binary);
            for (const string& line : lines)
            {
                output << line << "\n";
            }
            return static_cast<bool>(output.flush());
        }
        return false;
    }

    void Shutdown()
    {
        Receiver& r = receiver();
        Detach();
        // a stream that is still connecting can sit in the network stack for seconds, do not hold up the exit
        const auto deadline = clock::now() + chrono::milliseconds(1500);
        while (!r.threads.empty() && clock::now() < deadline)
        {
            collect_threads(r);
            this_thread::sleep_for(chrono::milliseconds(5));
        }
        for (auto& entry : r.threads)
        {
            entry.first.detach();
        }
        r.threads.clear();
        r.bookmarks.clear();
    }
}
