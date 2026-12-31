/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include <algorithm>
#include <cstdint>
#include <stdexcept>

SP_WARNINGS_OFF
#include <Windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
SP_WARNINGS_ON

namespace spartan::Video::media
{
    inline void check(HRESULT result)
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
                throw std::runtime_error("Install the Windows Media Feature Pack to use video.");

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

    // For encoders without a quality mode. Twice what YouTube asks for, so its own encode starts from a clean picture.
    inline uint32_t video_bitrate(uint32_t width, uint32_t height, double fps)
    {
        return static_cast<uint32_t>(std::clamp(width * height * fps * 0.25, 8.0e6, 150.0e6));
    }

    inline Microsoft::WRL::ComPtr<IMFMediaType> media_type(const GUID& major, const GUID& subtype)
    {
        Microsoft::WRL::ComPtr<IMFMediaType> type;
        check(MFCreateMediaType(&type));
        check(type->SetGUID(MF_MT_MAJOR_TYPE, major));
        check(type->SetGUID(MF_MT_SUBTYPE, subtype));
        return type;
    }
}
#endif
