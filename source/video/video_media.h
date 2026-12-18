/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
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
