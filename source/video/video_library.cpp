/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#ifdef _WIN32
#include "video_library.h"
#include "video_edit.h"
#include "../core/window.h"
#include "../world/world.h"
#include "../rendering/render_thread.h"
#include "../rendering/renderer.h"
#include "../rhi/texture.h"

SP_WARNINGS_OFF
#include <Windows.h>
#include <ShlObj.h>
#include <wrl/client.h>
SP_WARNINGS_ON

using namespace std;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace spartan::Video
{
    namespace
    {
        atomic<uint64_t> revision = 0;
        string message;
        vector<Clip> pending;
        // Windows can keep a clip open while recognizing speech or encoding a trim.
        // Accept library actions immediately and finish them after the reader closes.
        unordered_map<string, pair<Clip, string>> renames;
        chrono::steady_clock::time_point recycle_after;
        future<string> export_job;
        string exporting_source, exporting_output;

        struct ThumbnailData
        {
            fs::file_time_type modified;
            double seconds = 0;
            shared_ptr<RHI_Texture> texture;
            uint64_t used = 0;
        };
        struct DecodedThumbnail
        {
            string path;
            fs::file_time_type modified;
            double seconds = 0;
            vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
        };
        unordered_map<string, ThumbnailData> thumbnails;
        future<DecodedThumbnail> thumbnail_job;
        uint64_t last_use = 0;

        void upload_thumbnail()
        {
            if (!thumbnail_job.valid() || thumbnail_job.wait_for(chrono::seconds(0)) != future_status::ready ||
                Window::IsMinimized() || !Renderer::CanRecordVideo())
                return;
            auto image = thumbnail_job.get();
            if (thumbnails.size() >= 96 || thumbnails.contains(image.path))
            {
                RenderThread::WaitForIdle();
                if (thumbnails.size() >= 96)
                    thumbnails.erase(min_element(thumbnails.begin(), thumbnails.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; }));
            }
            auto& entry = thumbnails[image.path];
            entry = { image.modified, image.seconds, nullptr, ++last_use };
            if (!image.pixels.empty())
            {
                entry.texture = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, image.width, image.height, 1, 1, RHI_Format::R8G8B8A8_Unorm,
                    RHI_Texture_Srv | RHI_Texture_Rtv, "video_thumbnail");
                Renderer::QueueTextureRegionUpload(entry.texture, 0, 0, image.width, image.height, image.pixels.data());
            }
        }

        string utf8(const fs::path& path)
        {
            const auto value = path.u8string();
            return string(value.begin(), value.end());
        }

        fs::path native_path(const string& path)
        {
            return u8string(path.begin(), path.end());
        }

        fs::path notes_file(const string& path)
        {
            return native_path(path + ".notes.xml");
        }

        // A similarly named directory, link or unrelated XML document is not
        // part of the recording. Leave it alone on edit, rename and deletion.
        enum class Sidecar { Missing, Notes, Conflict };

        Sidecar sidecar_status(const fs::path& path)
        {
            error_code ec;
            const auto status = fs::symlink_status(path, ec);
            if (status.type() == fs::file_type::not_found)
                return Sidecar::Missing;
            pugi::xml_document doc;
            if (fs::is_regular_file(status) && doc.load_file(path.c_str()) && doc.child("walkthrough"))
                return Sidecar::Notes;
            return Sidecar::Conflict;
        }

        bool unchanged(const Clip& clip)
        {
            error_code ec;
            const auto path = native_path(clip.path);
            return fs::is_regular_file(fs::symlink_status(path, ec)) && fs::file_size(path, ec) == clip.bytes &&
                fs::last_write_time(path, ec) == clip.modified && !ec;
        }

        struct ShellSession
        {
            HRESULT result = OleInitialize(nullptr);
            ~ShellSession() { if (SUCCEEDED(result)) OleUninitialize(); }
        };

        // Delay the shell operation during the Undo window. Never fall back to
        // filesystem::remove when the Recycle Bin isn't available.
        bool recycle()
        {
            ShellSession session;
            ComPtr<IFileOperation> op;
            if (FAILED(session.result) || FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&op))) ||
                FAILED(op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOFX_EARLYFAILURE)))
                return false;

            auto enqueue = [&](const fs::path& path)
            {
                ComPtr<IShellItem> item;
                return SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
                    SUCCEEDED(op->DeleteItem(item.Get(), nullptr));
            };
            for (const Clip& clip : pending)
            {
                if (!unchanged(clip) || !enqueue(native_path(clip.path)))
                    return false;
                const auto sidecar = notes_file(clip.path);
                const auto status = sidecar_status(sidecar);
                if (status == Sidecar::Conflict || (status == Sidecar::Notes && !enqueue(sidecar)))
                    return false;
            }
            BOOL aborted = TRUE;
            return SUCCEEDED(op->PerformOperations()) && SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && !aborted;
        }

        void finish_trash()
        {
            if (!pending.empty())
            {
                if (!recycle())
                    message = "Could not recycle all selected files. Check the recordings folder.";
                pending.clear();
                ++revision;
            }
        }

        bool valid_name(const string& name)
        {
            if (name.empty() || name.back() == '.' || name.back() == ' ' || name.find_first_of("<>:\"/\\|?*") != string::npos ||
                any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; }))
                return false;
            string stem = name.substr(0, name.find('.'));
            for (char& c : stem)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            return stem != "CON" && stem != "PRN" && stem != "NUL" && stem != "AUX" &&
                !(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && isdigit(static_cast<unsigned char>(stem[3])));
        }
    }

    string Directory()
    {
        return utf8(fs::current_path() / "recordings");
    }

    RHI_Texture* Thumbnail(const Clip& clip, double& seconds)
    {
        auto it = thumbnails.find(clip.path);
        if (it != thumbnails.end() && it->second.modified == clip.modified)
        {
            it->second.used = ++last_use;
            seconds = it->second.seconds;
            return it->second.texture.get();
        }
        // Only visible rows request a decode. A single worker keeps scrolling responsive.
        if (!thumbnail_job.valid() && !IsRecording() && !IsSaving())
        {
            thumbnail_job = async(launch::async, [clip]
            {
                DecodedThumbnail image{ clip.path, clip.modified };
                if (!ReadThumbnail(clip.path, image.seconds, image.pixels, image.width, image.height))
                    image.pixels.clear();
                return image;
            });
        }
        return nullptr;
    }

    bool OpenDirectory()
    {
        error_code ec;
        const auto path = native_path(Directory());
        fs::create_directories(path, ec);
        return !ec && reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }

    string RecordingStem()
    {
        string world = utf8(native_path(World::GetName()).stem());
        if (!valid_name(world))
            world = "Walkthrough";
        const time_t stamp = time(nullptr);
        tm local = {};
        localtime_s(&local, &stamp);
        char date[32];
        strftime(date, sizeof(date), " - %Y-%m-%d %H-%M-%S", &local);
        return world + date;
    }

    vector<Clip> ListRecordings()
    {
        vector<Clip> clips;
        const string active = IsRecording() || IsSaving() ? Path() : "";
        const auto collect = [&](const fs::path& directory, bool legacy)
        {
            error_code ec;
            for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec))
            {
                const auto& path = it->path();
                if (_wcsicmp(path.extension().c_str(), L".mp4") || (legacy && !path.filename().native().starts_with(L"recording_")))
                    continue;
                Clip clip;
                clip.path = utf8(path);
                if (clip.path == active || clip.path == exporting_output ||
                    any_of(pending.begin(), pending.end(), [&](const Clip& c) { return c.path == clip.path; }))
                    continue;
                error_code err;
                if (!fs::is_regular_file(it->symlink_status(err)))
                    continue;
                clip.bytes = it->file_size(err);
                if (err || !clip.bytes)
                    continue;
                clip.modified = it->last_write_time(err);
                if (err)
                    continue;
                clip.name = utf8(path.stem());
                const time_t stamp = chrono::system_clock::to_time_t(chrono::clock_cast<chrono::system_clock>(clip.modified));
                tm local = {};
                localtime_s(&local, &stamp);
                char date[32];
                strftime(date, sizeof(date), "%d %b %Y  %H:%M", &local);
                clip.date = date;
                clip.markers = LoadNotes(clip.path).markers.size();
                clips.push_back(move(clip));
            }
        };
        collect(native_path(Directory()), false);
        collect(fs::current_path(), true);
        sort(clips.begin(), clips.end(), [](const Clip& a, const Clip& b) { return a.modified > b.modified; });
        return clips;
    }

    Notes LoadNotes(const string& path)
    {
        Notes notes;
        pugi::xml_document doc;
        if (!doc.load_file(notes_file(path).c_str()))
            return notes;
        const auto root = doc.child("walkthrough");
        notes.speech_error = root.attribute("speech_error").as_string();
        for (const auto node : root.children("marker"))
        {
            Marker m;
            m.seconds = node.attribute("time").as_double();
            m.text = node.text().as_string();
            if (node.attribute("world"))
            {
                m.world = node.attribute("world").as_string();
                m.position = { node.attribute("x").as_float(), node.attribute("y").as_float(), node.attribute("z").as_float() };
                m.rotation = { node.attribute("qx").as_float(), node.attribute("qy").as_float(), node.attribute("qz").as_float(), node.attribute("qw").as_float() };
                m.camera = !m.world.empty() && isfinite(m.position.LengthSquared()) && abs(m.rotation.LengthSquared() - 1.0f) < 0.01f;
            }
            if (isfinite(m.seconds) && m.seconds >= 0)
                notes.markers.push_back(move(m));
        }
        for (const auto node : root.children("speech"))
        {
            const double seconds = node.attribute("time").as_double();
            if (isfinite(seconds) && seconds >= 0)
                notes.speech.push_back({ seconds, node.text().as_string(), node.attribute("feedback").as_bool() });
        }
        return notes;
    }

    bool SaveNotes(const string& path, const Notes& notes)
    {
        const auto file = notes_file(path);
        if (sidecar_status(file) == Sidecar::Conflict)
            return false;
        pugi::xml_document doc;
        auto root = doc.append_child("walkthrough");
        if (!notes.speech_error.empty())
            root.append_attribute("speech_error") = notes.speech_error.c_str();
        for (const Marker& m : notes.markers)
        {
            auto node = root.append_child("marker");
            node.append_attribute("time") = m.seconds;
            node.text().set(m.text.c_str());
            if (m.camera)
            {
                node.append_attribute("world") = m.world.c_str();
                node.append_attribute("x") = m.position.x;
                node.append_attribute("y") = m.position.y;
                node.append_attribute("z") = m.position.z;
                node.append_attribute("qx") = m.rotation.x;
                node.append_attribute("qy") = m.rotation.y;
                node.append_attribute("qz") = m.rotation.z;
                node.append_attribute("qw") = m.rotation.w;
            }
        }
        for (const auto& segment : notes.speech)
        {
            auto node = root.append_child("speech");
            node.append_attribute("time") = segment.seconds;
            node.append_attribute("feedback") = segment.feedback;
            node.text().set(segment.text.c_str());
        }
        auto temp = file;
        temp += L"." + to_wstring(GetCurrentProcessId()) + L".tmp";
        if (doc.save_file(temp.c_str()) && MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
            return true;
        error_code ec;
        fs::remove(temp, ec);
        SP_LOG_ERROR("Could not save notes for %s", path.c_str());
        return false;
    }

    void SaveCapture(const string& path, const vector<Marker>& markers, bool mic)
    {
        if (!markers.empty() && !SaveNotes(path, Notes{markers}))
            throw runtime_error("Could not write marker data.");
        if (mic && auto_transcribe && !Transcribe(path))
            SP_LOG_WARNING("Transcription queue busy. Retry from the video player.");
        ++revision;
    }

    bool RenameClip(const Clip& clip, const string& name, string& error)
    {
        if (!valid_name(name))
        {
            error = "Enter a valid file name without an extension.";
            return false;
        }
        if (clip.name == name)
        {
            renames.erase(clip.path);
            return true;
        }
        const fs::path source = native_path(clip.path);
        const fs::path target = native_path(Directory()) / native_path(name + ".mp4");
        const auto old_notes = notes_file(clip.path);
        const auto new_notes = notes_file(utf8(target));
        error_code ec;
        fs::create_directories(target.parent_path(), ec);
        if (ec || !unchanged(clip))
        {
            error = "File unavailable or changed. Refresh the library.";
            return false;
        }
        if (Transcribing(clip.path) || Exporting(clip.path))
        {
            renames[clip.path] = { clip, name };
            message = "Will rename to " + name + " when processing finishes.";
            return true;
        }
        const auto status = sidecar_status(old_notes);
        const bool has_notes = status == Sidecar::Notes;
        // MoveFileW refuses to overwrite another clip, including races with another editor.
        if (status == Sidecar::Conflict || (!has_notes && sidecar_status(new_notes) != Sidecar::Missing) ||
            !MoveFileW(source.c_str(), target.c_str()))
        {
            error = "Could not rename clip. Check the name and whether the file is in use.";
            return false;
        }
        if (has_notes && !MoveFileW(old_notes.c_str(), new_notes.c_str()))
        {
            error = MoveFileW(target.c_str(), source.c_str()) ? "Could not rename the accompanying notes." : "Could not restore the original name. Check the recordings folder.";
            ++revision;
            return false;
        }
        ++revision;
        return true;
    }

    bool CopyClip(const string& path, bool drag)
    {
        ShellSession session;
        ComPtr<IShellItem> item;
        ComPtr<IShellItemArray> items;
        ComPtr<IDataObject> data;
        if (FAILED(session.result) || FAILED(SHCreateItemFromParsingName(native_path(path).c_str(), nullptr, IID_PPV_ARGS(&item))) ||
            FAILED(SHCreateShellItemArrayFromShellItem(item.Get(), IID_PPV_ARGS(&items))) ||
            FAILED(items->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data))))
            return false;
        if (!drag)
            return SUCCEEDED(OleSetClipboard(data.Get())) && SUCCEEDED(OleFlushClipboard());

        DWORD effect = 0;
        const auto owner = static_cast<HWND>(Window::GetHandleRaw());
        return SUCCEEDED(SHDoDragDrop(owner, data.Get(), nullptr, DROPEFFECT_COPY, &effect));
    }

    void Trash(const vector<Clip>& clips)
    {
        for (const Clip& clip : clips)
        {
            renames.erase(clip.path);
            pending.push_back(clip);
        }
        recycle_after = chrono::steady_clock::now() + chrono::seconds(8);
        ++revision;
    }

    size_t PendingTrash() { return pending.size(); }
    void UndoTrash() { pending.clear(); ++revision; }

    string OutputPath(const string& source, const string& suffix, const string& extension)
    {
        error_code ec;
        const auto dir = native_path(Directory());
        fs::create_directories(dir, ec);
        const string stem = utf8(native_path(source).stem()) + " - " + suffix;
        for (int i = 0; !ec && i < 10000; ++i)
        {
            const auto file = dir / native_path(stem + (i ? " " + to_string(i + 1) : "") + extension);
            if (!fs::exists(file, ec) && !ec && !fs::exists(notes_file(utf8(file)), ec) && !ec)
                return utf8(file);
        }
        return {};
    }

    bool Exporting(const string& path)
    {
        return !exporting_source.empty() && (path.empty() || exporting_source == path);
    }

    bool Extract(const string& source, double start, double end)
    {
        if (Exporting() || end <= start)
            return false;
        const string output = OutputPath(source, "Clip", ".mp4");
        if (output.empty())
            return false;
        exporting_source = source;
        exporting_output = output;
        export_job = async(launch::async, [source, output, start, end]() -> string
        {
            string error;
            if (!ExportClip(source, output, start, end, error))
                return error;
            // Each new clip owns its notes. Rebase both camera marks and spoken feedback.
            Notes notes = LoadNotes(source);
            auto trim = [&](auto& list)
            {
                // The timeline uses floats while the recording uses 100 ns ticks.
                // A cut made by clicking a marker should keep that marker.
                erase_if(list, [&](const auto& entry) { return entry.seconds < start - 0.001 || entry.seconds >= end; });
                for (auto& entry : list)
                    entry.seconds = max(0.0, entry.seconds - start);
            };
            trim(notes.markers);
            trim(notes.speech);
            if ((!notes.markers.empty() || !notes.speech.empty()) && !SaveNotes(output, notes))
                return "Clip exported, but its notes could not be saved.";
            return "Saved " + utf8(native_path(output).filename());
        });
        return true;
    }

    uint64_t LibraryRevision() { return revision.load(); }
    string LibraryMessage() { return exchange(message, {}); }

    void TickLibrary()
    {
        upload_thumbnail();
        if (export_job.valid() && export_job.wait_for(chrono::seconds(0)) == future_status::ready)
        {
            message = export_job.get();
            exporting_source.clear();
            exporting_output.clear();
            ++revision;
        }
        Transcript result;
        while (TakeTranscript(result))
        {
            error_code ec;
            if (!fs::is_regular_file(native_path(result.path), ec))
                continue;
            Notes notes = LoadNotes(result.path);
            notes.speech_error = result.error;
            if (!result.segments.empty())
                notes.speech = move(result.segments);
            if (!SaveNotes(result.path, notes))
                message = "Could not save the transcript.";
            ++revision;
        }
        if (!pending.empty() && chrono::steady_clock::now() >= recycle_after &&
            none_of(pending.begin(), pending.end(), [](const Clip& clip) { return Transcribing(clip.path) || Exporting(clip.path); }))
            finish_trash();

        if (!IsPlaying())
        {
            for (auto it = renames.begin(); it != renames.end(); )
            {
                if (Transcribing(it->first) || Exporting(it->first))
                {
                    ++it;
                    continue;
                }
                auto [clip, name] = move(it->second);
                it = renames.erase(it);
                if (RenameClip(clip, name, message))
                    message = "Renamed to " + name;
            }
        }
    }

    void ShutdownLibrary()
    {
        if (thumbnail_job.valid())
            thumbnail_job.get();
        if (!thumbnails.empty())
            RenderThread::WaitForIdle();
        thumbnails.clear();
        if (export_job.valid())
            export_job.wait();
        ShutdownTranscription();
        TickLibrary();
        finish_trash();
    }
}
#endif
