/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include <string>
#include <vector>

namespace spartan::Video
{
    struct SpeechSegment
    {
        double seconds = 0;
        std::string text;
        bool feedback = false;
    };

    struct Transcript
    {
        std::string path, error;
        std::vector<SpeechSegment> segments;
    };

    // The recorder and editor may enqueue clips concurrently. Results are drained on the editor thread.
    bool Transcribe(const std::string& path);
    bool Transcribing(const std::string& path);
    bool TakeTranscript(Transcript& result);
    void ShutdownTranscription();
}
#endif
