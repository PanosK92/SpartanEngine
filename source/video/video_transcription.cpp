/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#if defined(_WIN32)
#include "video_transcription.h"
#include "video_media.h"
#include <condition_variable>
#include <thread>

SP_WARNINGS_OFF
#include <sapi.h>
SP_WARNINGS_ON
#pragma comment(lib, "sapi.lib")

using namespace std;
using Microsoft::WRL::ComPtr;

namespace spartan::Video
{
    namespace
    {
        using media::check;

        // A single offline recognizer processes the mixed recording after the encoder has closed it.
        // No microphone, external service, speech model download or intermediate audio file is needed.
        constexpr WAVEFORMATEX pcm = { WAVE_FORMAT_PCM, 1, 16'000, 32'000, 2, 16, 0 };
        mutex speech_mutex;
        condition_variable_any queued;
        deque<string> jobs;
        deque<Transcript> completed;
        jthread worker;

        // Keep the original wording. English requests and problem descriptions are suggestions,
        // not authoritative edits, and all other utterances remain available in the transcript.
        bool feedback_cue(const string& text)
        {
            string words = " ";
            for (const unsigned char c : text)
                words += isalnum(c) ? static_cast<char>(tolower(c)) : ' ';
            words += ' ';

            static constexpr string_view cues[] = {
                " please ", " fix ", " check ", " adjust ", " change ", " remove ", " replace ", " add ",
                " move ", " reduce ", " increase ", " lower ", " raise ", " improve ", " make ", " correct ",
                " should ", " could we ", " can we ", " need ", " needs ", " have to ", " would like ",
                " too ", " wrong ", " broken ", " missing ", " problem ", " issue ", " bug ", " looks off ",
                " clipping ", " flickering ", " floating ", " stuck ", " doesn t ", " shouldn t ", " to do "
            };
            return any_of(begin(cues), end(cues), [&](string_view cue) { return words.find(cue) != string::npos; });
        }

        void recognize(IStream* audio, double start, Transcript& result, stop_token stop)
        {
            check(audio->Seek({}, STREAM_SEEK_SET, nullptr));
            ComPtr<ISpStream> stream;
            check(CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&stream)));
            check(stream->SetBaseStream(audio, SPDFID_WaveFormatEx, &pcm));

            ComPtr<ISpRecognizer> recognizer;
            check(CoCreateInstance(CLSID_SpInprocRecognizer, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&recognizer)));
            ComPtr<ISpRecoContext> context;
            ComPtr<ISpRecoGrammar> grammar;
            if (FAILED(recognizer->SetInput(stream.Get(), TRUE)) ||
                FAILED(recognizer->CreateRecoContext(&context)) ||
                FAILED(context->CreateGrammar(1, &grammar)) ||
                FAILED(grammar->LoadDictation(nullptr, SPLO_STATIC)))
                throw runtime_error("Install a Windows desktop speech recognition language for offline dictation.");

            constexpr ULONGLONG events = SPFEI(SPEI_RECOGNITION) | SPFEI(SPEI_END_SR_STREAM);
            check(context->SetInterest(events, events));
            check(context->SetNotifyWin32Event());
            check(grammar->SetDictationState(SPRS_ACTIVE));
            check(recognizer->SetRecoState(SPRST_ACTIVE_ALWAYS));
            const auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
            while (!stop.stop_requested())
            {
                if (chrono::steady_clock::now() > deadline)
                    throw runtime_error("Windows speech recognition timed out. Try a shorter recording.");
                check(context->WaitForNotifyEvent(100));
                SPEVENT event = {};
                ULONG count = 0;
                check(context->GetEvents(1, &event, &count));
                if (!count)
                    continue;
                if (event.eEventId == SPEI_END_SR_STREAM)
                {
                    check(static_cast<HRESULT>(event.lParam));
                    return;
                }

                ComPtr<ISpRecoResult> phrase;
                phrase.Attach(reinterpret_cast<ISpRecoResult*>(event.lParam));
                SPRECORESULTTIMES times = {};
                check(phrase->GetResultTimes(&times));
                wchar_t* words = nullptr;
                check(phrase->GetText(SP_GETWHOLEPHRASE, SP_GETWHOLEPHRASE, TRUE, &words, nullptr));
                unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(words, CoTaskMemFree);
                const int size = WideCharToMultiByte(CP_UTF8, 0, words, -1, nullptr, 0, nullptr, nullptr);
                if (size > 1)
                {
                    string text(size, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, words, -1, text.data(), size, nullptr, nullptr);
                    text.pop_back();
                    result.segments.push_back({ start + times.ullStart / 10'000'000.0, text, feedback_cue(text) });
                }
            }
            recognizer->SetRecoState(SPRST_INACTIVE_WITH_PURGE);
        }

        void transcribe(Transcript& result, stop_token stop)
        {
            media::MediaSession session;
            const filesystem::path path(u8string_view(reinterpret_cast<const char8_t*>(result.path.data()), result.path.size()));
            ComPtr<IMFSourceReader> reader;
            check(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
            check(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE));
            constexpr DWORD stream = MF_SOURCE_READER_FIRST_AUDIO_STREAM;
            if (FAILED(reader->SetStreamSelection(stream, TRUE)))
                throw runtime_error("This recording has no audio track.");
            auto type = media::media_type(MFMediaType_Audio, MFAudioFormat_PCM);
            check(MFInitMediaTypeFromWaveFormatEx(type.Get(), &pcm, sizeof(pcm)));
            check(reader->SetCurrentMediaType(stream, nullptr, type.Get()));

            // Keep memory bounded on long walkthroughs. Prefer cutting at a pause near the
            // three-minute mark, and take each chunk's start time from the source video.
            bool done = false;
            while (!stop.stop_requested() && !done)
            {
                ComPtr<IStream> audio;
                check(CreateStreamOnHGlobal(nullptr, TRUE, &audio));
                DWORD bytes = 0, quiet = 0;
                LONGLONG start = 0;
                while (!stop.stop_requested() && !done && bytes < 210 * pcm.nAvgBytesPerSec)
                {
                    ComPtr<IMFSample> sample;
                    DWORD flags = 0;
                    LONGLONG time = 0;
                    check(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample));
                    if (flags & MF_SOURCE_READERF_ERROR)
                        throw runtime_error("Could not decode audio for transcription.");
                    done = (flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0;
                    if (!sample)
                        continue;
                    if (!bytes)
                        start = time;
                    ComPtr<IMFMediaBuffer> buffer;
                    check(sample->ConvertToContiguousBuffer(&buffer));
                    BYTE* data = nullptr;
                    DWORD size = 0;
                    check(buffer->Lock(&data, nullptr, &size));
                    const auto samples = reinterpret_cast<const int16_t*>(data);
                    if (bytes >= 180 * pcm.nAvgBytesPerSec)
                        quiet = all_of(samples, samples + size / 2, [](int s) { return abs(s) < 512; }) ? quiet + size : 0;
                    const HRESULT written = audio->Write(data, size, nullptr);
                    buffer->Unlock();
                    check(written);
                    bytes += size;
                    if (quiet >= pcm.nAvgBytesPerSec / 4)
                        break;
                }
                if (bytes && !stop.stop_requested())
                    recognize(audio.Get(), max(0LL, start) / 10'000'000.0, result, stop);
            }
            if (result.segments.empty())
                result.error = "No speech recognized. Check the recording and Windows speech language.";
        }

        void run(stop_token stop)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            unique_lock lock(speech_mutex);
            while (queued.wait(lock, stop, [] { return !jobs.empty(); }) && !stop.stop_requested())
            {
                Transcript result;
                result.path = jobs.front();
                lock.unlock();
                try
                {
                    transcribe(result, stop);
                }
                catch (HRESULT error)
                {
                    char message[160];
                    snprintf(message, sizeof(message), "Could not transcribe this recording (Windows error 0x%08lX).", static_cast<unsigned long>(error));
                    result.error = message;
                }
                catch (const exception& error)
                {
                    result.error = error.what();
                }
                lock.lock();
                if (stop.stop_requested())
                    return;
                jobs.pop_front();
                completed.push_back(move(result));
            }
        }

        bool pending(const string& path)
        {
            return find(jobs.begin(), jobs.end(), path) != jobs.end() ||
                any_of(completed.begin(), completed.end(), [&](const Transcript& result) { return result.path == path; });
        }
    }

    bool Transcribe(const string& path)
    {
        lock_guard lock(speech_mutex);
        if (path.empty() || jobs.size() + completed.size() >= 8 || pending(path))
            return false;
        if (!worker.joinable())
            worker = jthread(run);
        jobs.push_back(path);
        queued.notify_one();
        return true;
    }

    bool Transcribing(const string& path)
    {
        lock_guard lock(speech_mutex);
        return pending(path);
    }

    bool TakeTranscript(Transcript& result)
    {
        lock_guard lock(speech_mutex);
        if (completed.empty())
            return false;
        result = move(completed.front());
        completed.pop_front();
        return true;
    }

    void ShutdownTranscription()
    {
        // The recorder has joined by this point. Let TickLibrary persist any finished
        // transcripts and offer a retry for work interrupted by closing the editor.
        worker = {};
        lock_guard lock(speech_mutex);
        for (const string& path : jobs)
            completed.push_back({ path, "Transcription interrupted. Transcribe again to finish.", {} });
        jobs.clear();
    }
}
#endif
