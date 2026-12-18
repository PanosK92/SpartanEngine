/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#ifdef _WIN32
#include "video.h"
#include "video_transcription.h"
#include <filesystem>

namespace spartan::Video
{
    struct Clip
    {
        std::string path, name, date;
        std::uintmax_t bytes = 0;
        std::filesystem::file_time_type modified;
        size_t markers = 0;
    };

    struct Notes
    {
        std::vector<Marker> markers;
        std::vector<SpeechSegment> speech;
        std::string speech_error;
    };

    std::vector<Clip> ListRecordings();
    RHI_Texture* Thumbnail(const Clip& clip, double& seconds);
    Notes LoadNotes(const std::string& path);
    bool SaveNotes(const std::string& path, const Notes& notes);
    bool RenameClip(const Clip& clip, const std::string& name, std::string& error);
    bool CopyClip(const std::string& path, bool drag);
    bool OpenDirectory();
    void Trash(const std::vector<Clip>& clips);
    size_t PendingTrash();
    void UndoTrash();

    std::string OutputPath(const std::string& source, const std::string& suffix, const std::string& extension);
    bool Extract(const std::string& source, double start, double end);
    bool Exporting(const std::string& path = {});
    uint64_t LibraryRevision();
    std::string LibraryMessage();
}
#endif
