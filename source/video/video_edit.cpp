/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"

#if defined(_WIN32)
#include "video_edit.h"
#include "video_media.h"

SP_WARNINGS_OFF
#include <Windows.h>
#include <SDL3/SDL.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Editing.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Transcoding.h>
#include <winrt/Windows.Storage.h>
SP_WARNINGS_ON
#pragma comment(lib, "windowsapp.lib")

using namespace std;

namespace spartan::Video
{
    namespace
    {
        filesystem::path native_path(const string& path)
        {
            return filesystem::absolute(u8string(path.begin(), path.end())).make_preferred();
        }

        // Keep unfinished exports out of the library. MoveFile never replaces
        // an existing file, even if another editor saved to that name first.
        struct ExportFile
        {
            filesystem::path destination, temporary;

            explicit ExportFile(const string& path) : destination(native_path(path))
            {
                if (filesystem::exists(destination))
                    throw runtime_error("A file already exists with that name.");
                temporary = destination;
                temporary += L"." + to_wstring(GetCurrentProcessId()) + L".part";
                HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE)
                    throw runtime_error("Could not create the export file. Check the recordings folder.");
                CloseHandle(file);
            }

            ~ExportFile()
            {
                if (!temporary.empty())
                    DeleteFileW(temporary.c_str());
            }

            void publish()
            {
                if (!MoveFileW(temporary.c_str(), destination.c_str()))
                    throw runtime_error("Could not save the export. Check for an existing file with the same name.");
                temporary.clear();
            }
        };

        void render_clip(const filesystem::path& source, const filesystem::path& destination, double begin, double end)
        {
            using namespace winrt::Windows::Media;
            using winrt::Windows::Storage::StorageFile;
            using winrt::Windows::Foundation::TimeSpan;
            struct Apartment
            {
                Apartment()  { winrt::init_apartment(); }
                ~Apartment() { winrt::uninit_apartment(); }
            } apartment;

            auto input = StorageFile::GetFileFromPathAsync(source.native()).get();
            auto clip = Editing::MediaClip::CreateFromFileAsync(input).get();
            const auto length = clip.OriginalDuration();
            const double duration = chrono::duration<double>(length).count();
            if (!isfinite(begin) || !isfinite(end) || begin < 0 || begin >= duration || end <= begin)
                throw runtime_error("Select a start and end within the recording.");

            clip.TrimTimeFromStart(chrono::round<TimeSpan>(chrono::duration<double>(begin)));
            clip.TrimTimeFromEnd(length - chrono::round<TimeSpan>(chrono::duration<double>(min(end, duration))));
            Editing::MediaComposition composition;
            composition.Clips().Append(clip);

            // Precise cuts work between keyframes too. Preserve the recording's
            // original frame size and omit the soundtrack for silent takes.
            auto profile = composition.CreateDefaultEncodingProfile();
            const auto video = clip.GetVideoEncodingProperties();
            profile.Video().Width(video.Width());
            profile.Video().Height(video.Height());
            const auto rate = video.FrameRate();
            const double fps = rate.Numerator() && rate.Denominator() ? static_cast<double>(rate.Numerator()) / rate.Denominator() : 60.0;
            profile.Video().FrameRate().Numerator(rate.Numerator() ? rate.Numerator() : 60);
            profile.Video().FrameRate().Denominator(rate.Denominator() ? rate.Denominator() : 1);
            // The cut is encoded a second time. Give it room, or it loses quality the recording still has.
            profile.Video().ProfileId(MediaProperties::H264ProfileIds::High());
            profile.Video().Bitrate(max(video.Bitrate(), media::video_bitrate(video.Width(), video.Height(), fps)));
            if (clip.EmbeddedAudioTracks().Size() == 0)
                profile.Audio(nullptr);

            auto output = StorageFile::GetFileFromPathAsync(destination.native()).get();
            const auto result = composition.RenderToFileAsync(output, Editing::MediaTrimmingPreference::Precise, profile).get();
            if (result != Transcoding::TranscodeFailureReason::None)
                throw runtime_error("Windows could not encode the selection. Check the video codecs and available disk space.");
        }

        // Anti-aliased strokes in source pixels. Clipping the bounding box
        // lets a circle or arrowhead extend past the edge of the picture.
        void draw_mark(vector<uint8_t>& rgba, int w, int h, const Annotation& mark)
        {
            const float x1 = mark.x1 * w, y1 = mark.y1 * h;
            const float x2 = mark.x2 * w, y2 = mark.y2 * h;
            const float half_width = max(1.0f, h * 0.002f);
            auto stroke = [&](float left, float top, float right, float bottom, auto distance)
            {
                const int pad = static_cast<int>(ceil(half_width)) + 1;
                const int xmax = min(w, static_cast<int>(right) + pad);
                const int ymax = min(h, static_cast<int>(bottom) + pad);
                for (int y = max(0, static_cast<int>(top) - pad); y < ymax; ++y)
                {
                    for (int x = max(0, static_cast<int>(left) - pad); x < xmax; ++x)
                    {
                        const float alpha = clamp(half_width + 0.5f - distance(x + 0.5f, y + 0.5f), 0.0f, 1.0f);
                        if (alpha == 0)
                            continue;
                        uint8_t* pixel = rgba.data() + (y * w + x) * 4;
                        constexpr uint8_t gold[] = {255, 211, 64};
                        for (int c = 0; c < 3; ++c)
                            pixel[c] = static_cast<uint8_t>(pixel[c] + (gold[c] - pixel[c]) * alpha);
                        pixel[3] = 255;
                    }
                }
            };
            if (mark.circle)
            {
                const float radius = hypot(x2 - x1, y2 - y1);
                stroke(x1 - radius, y1 - radius, x1 + radius, y1 + radius,
                    [&](float x, float y) { return abs(hypot(x - x1, y - y1) - radius); });
                return;
            }

            auto line = [&](float a, float b)
            {
                const float dx = a - x2, dy = b - y2;
                const float length2 = max(0.001f, dx * dx + dy * dy);
                stroke(min(a, x2), min(b, y2), max(a, x2), max(b, y2), [&](float x, float y)
                {
                    const float t = clamp(((x - x2) * dx + (y - y2) * dy) / length2, 0.0f, 1.0f);
                    return hypot(x - x2 - t * dx, y - y2 - t * dy);
                });
            };
            line(x1, y1);
            const float angle = atan2(y1 - y2, x1 - x2);
            for (float delta : {-0.5f, 0.5f})
                line(x2 + 0.026f * h * cos(angle + delta), y2 + 0.026f * h * sin(angle + delta));
        }
    }

    bool SaveScreenshot(const string& output_path, const vector<Annotation>& marks, string& error)
    {
        error.clear();
        try
        {
            uint32_t width = 0, height = 0;
            vector<uint8_t> rgba;
            if (!CopyPreview(width, height, rgba))
                throw runtime_error("Wait for a frame to appear before saving.");
            for (const Annotation& mark : marks)
                draw_mark(rgba, width, height, mark);

            ExportFile file(output_path);
            unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(SDL_CreateSurfaceFrom(
                width, height, SDL_PIXELFORMAT_RGBA32, rgba.data(), width * 4), SDL_DestroySurface);
            const auto temporary = file.temporary.u8string();
            if (!surface || !SDL_SavePNG(surface.get(), reinterpret_cast<const char*>(temporary.c_str())))
                throw runtime_error(SDL_GetError());
            file.publish();
            return true;
        }
        catch (const exception& e)
        {
            error = e.what();
            return false;
        }
    }

    bool ExportClip(const string& source, const string& output_path, double begin, double end, string& error)
    {
        error.clear();
        try
        {
            ExportFile file(output_path);
            render_clip(native_path(source), file.temporary, begin, end);
            file.publish();
            return true;
        }
        catch (const winrt::hresult_error& e)
        {
            error = "Could not export the clip. " + winrt::to_string(e.message());
        }
        catch (const exception& e)
        {
            error = e.what();
        }
        return false;
    }
}
#endif
