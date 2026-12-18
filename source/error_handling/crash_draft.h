/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <Windows.h>
#include <mapi.h>
#include <filesystem>
#include <string>
#pragma comment(lib, "advapi32.lib")

namespace spartan::crash_report
{
    enum class DraftResult { reviewed, cancelled, unavailable };

    // Windows ships the MAPI stub even on PCs with webmail only. Calling it
    // without a registered provider can display a confusing setup error.
    inline bool has_mail_provider()
    {
        constexpr wchar_t key[] = L"Software\\Clients\\Mail";
        wchar_t client[256] = {};
        for (HKEY hive : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE })
        {
            DWORD size = sizeof(client);
            if (RegGetValueW(hive, key, nullptr, RRF_RT_REG_SZ, nullptr, client, &size) != ERROR_SUCCESS || !client[0])
                continue;

            const std::wstring provider = std::wstring(key) + L"\\" + client;
            for (const wchar_t* value : { L"DLLPath", L"MSIComponentID" })
            {
                DWORD bytes = 0;
                if (RegGetValueW(HKEY_LOCAL_MACHINE, provider.c_str(), value, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) == ERROR_SUCCESS
                    && bytes > sizeof(wchar_t))
                    return true;
            }
            return false;
        }
        return false;
    }

    inline DraftResult open_draft(HWND parent, const std::wstring& email, const std::wstring& subject,
        const std::wstring& body, const std::wstring& file)
    {
        std::error_code error;
        if (email.empty() || file.empty() || !std::filesystem::is_regular_file(file, error) || !has_mail_provider())
            return DraftResult::unavailable;

        const auto path = std::filesystem::absolute(file, error);
        if (error) return DraftResult::unavailable;

        // Keep writable strings and the attachment alive for the whole modal call.
        std::wstring address = L"SMTP:" + email, name = email, title = subject, text = body;
        std::wstring full_path = path.wstring(), filename = path.filename().wstring();
        MapiRecipDescW recipient = {};
        recipient.ulRecipClass = MAPI_TO;
        recipient.lpszName = name.data();
        recipient.lpszAddress = address.data();
        MapiFileDescW attachment = {};
        attachment.nPosition = static_cast<ULONG>(-1);
        attachment.lpszPathName = full_path.data();
        attachment.lpszFileName = filename.data();
        MapiMessageW message = {};
        message.lpszSubject = title.data();
        message.lpszNoteText = text.data();
        message.nRecipCount = 1;
        message.lpRecips = &recipient;
        message.nFileCount = 1;
        message.lpFiles = &attachment;

        HMODULE module = LoadLibraryExW(L"mapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return DraftResult::unavailable;

        const auto compose = reinterpret_cast<LPMAPISENDMAILW>(GetProcAddress(module, "MAPISendMailW"));
        // Always show the editor. Never retry without MAPI_DIALOG or after Cancel.
        const ULONG result = compose ? compose(0, reinterpret_cast<ULONG_PTR>(parent), &message, MAPI_DIALOG, 0) : MAPI_E_NOT_SUPPORTED;
        FreeLibrary(module);
        if (result == SUCCESS_SUCCESS) return DraftResult::reviewed;
        if (result == MAPI_E_USER_ABORT) return DraftResult::cancelled;
        return DraftResult::unavailable;
    }
}
