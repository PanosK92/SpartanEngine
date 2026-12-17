/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

// Runs only in the Windows helper, after releasing the failed process.
// No renderer, engine logging, uploads, or dependency on a working game UI.
#include "../core/GameManifest.h"
#include "../io/pugixml.hpp"
#include "ErrorHandler.h"
#include <commctrl.h>
#include <shellapi.h>
#include <filesystem>
#include <string>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace spartan::crash_report
{
    struct Contact
    {
        std::string product = "Spartan";
        std::string email;
    };

    // A helper starts before GameManifest::Load. Use the installed manifest
    // for a shipped title and the project's Build Game settings for an editor.
    inline Contact contact()
    {
        Contact result;
        std::wstring exe(32768, L'\0');
        exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
        const auto manifest = std::filesystem::path(exe).parent_path() / "game.xml";
        pugi::xml_document doc;
        if (GetFileAttributesW(manifest.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            if (doc.load_file(manifest.c_str()))
            {
                const auto game = doc.child("Game");
                result.product = std::string(game.attribute("name").as_string("Game")) + " " + game.attribute("version").as_string();
                result.email = game.attribute("crash_report_email").as_string();
            }
        }
        else if (doc.load_file("settings/game_build.xml"))
        {
            const auto game = doc.child("GameBuild");
            result.product = game.child("name").text().as_string("Spartan");
            result.email = game.child("crash_report_email").text().as_string();
        }
        if (!GameManifest::IsCrashReportEmailValid(result.email)) result.email.clear();
        if (result.product.empty() || result.product.size() > 96) result.product = "Game";
        for (char& c : result.product)
            if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
        return result;
    }

    inline std::wstring wide(const std::string& text)
    {
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        if (n < 1) return {};
        std::wstring result(n, 0);
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), n);
        result.resize(n - 1);
        return result;
    }

    inline std::wstring encode(const std::string& text)
    {
        constexpr wchar_t hex[] = L"0123456789ABCDEF";
        std::wstring result;
        for (unsigned char c : text)
        {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
                result += c;
            else
            {
                result += L'%';
                result += hex[c >> 4];
                result += hex[c & 15];
            }
        }
        return result;
    }

    inline bool copy_text(HWND window, const std::wstring& report)
    {
        const size_t bytes = (report.size() + 1) * sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!memory) return false;
        if (void* data = GlobalLock(memory))
        {
            memcpy(data, report.c_str(), bytes);
            GlobalUnlock(memory);
            if (OpenClipboard(window))
            {
                const bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
                CloseClipboard();
                if (copied) return true; // Clipboard owns the memory.
            }
        }
        GlobalFree(memory);
        return false;
    }

    struct Dialog
    {
        std::wstring preview;
        std::wstring draft;
        std::wstring folder;
    };
    enum { draft_button = 101, copy_button, folder_button };

    inline HRESULT CALLBACK action(HWND window, UINT message, WPARAM button, LPARAM, LONG_PTR data)
    {
        if (message != TDN_BUTTON_CLICKED || button == IDCANCEL || button == IDCLOSE) return S_OK;
        const auto& dialog = *reinterpret_cast<const Dialog*>(data);
        const wchar_t* status = nullptr;
        if (button == copy_button)
            status = copy_text(window, dialog.preview) ? L"Report copied. Paste it into your email." : L"Couldn't copy. Try again or expand the report below.";
        else if (button == folder_button || button == draft_button)
        {
            const bool mail = button == draft_button;
            const auto& target = mail ? dialog.draft : dialog.folder;
            const bool opened = !target.empty() && reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
            if (mail)
                status = opened ? L"Check your email app. Review the draft and press Send there." : L"Couldn't open your email app. Copy the report and paste it into an email instead.";
            else
                status = opened ? L"Keep these files private. They can contain personal information." : L"Couldn't open the folder.";
        }
        if (status) SendMessageW(window, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, reinterpret_cast<LPARAM>(status));
        return S_FALSE; // Keep other actions and the local report available.
    }

    inline std::string failure(int category, DWORD code)
    {
        if (category >= 0)
        {
            switch (static_cast<ErrorCategory>(category))
            {
                case ErrorCategory::GraphicsMemory: return "Out of graphics memory";
                case ErrorCategory::SystemMemory:   return "Out of system memory";
                case ErrorCategory::DeviceLost:     return "Graphics device stopped responding";
                case ErrorCategory::GraphicsApi:    return "Graphics operation failed";
                case ErrorCategory::Internal:       return "Internal error";
            }
        }
        char error[64];
        snprintf(error, sizeof(error), "Native exception 0x%08lX", code);
        return error;
    }

    inline void show(int category, DWORD code, const std::string& stack, const wchar_t* file, bool dump)
    {
        const Contact to = contact();
        const std::string summary = to.product + "\r\n" + version::c_str() + "\r\n" + failure(category, code) +
            (stack.empty() ? "" : "\r\nImage stamp, size and frame offsets (hex): " + stack);
        Dialog dialog;
        dialog.preview = wide(summary);
        if (file && *file) dialog.folder = std::filesystem::absolute(file).parent_path().wstring();
        std::wstring body = dump ? L"We saved a file called a crash dump on this computer." :
            !dialog.folder.empty() ? L"We saved an error report on this computer." : L"We couldn't save a file on this computer.";
        if (category >= 0) body += L"\n" + wide(failure(category, code)) + L".";
        if (category == static_cast<int>(ErrorCategory::GraphicsMemory)) body += L" Try lowering graphics settings next time.";
        if (category == static_cast<int>(ErrorCategory::SystemMemory)) body += L" Try closing other apps before restarting.";
        body += L"\n\nA short report can help the developer find and fix the problem. It includes the version, error and available crash location. Your logs and memory stay on this computer.";
        TASKDIALOG_BUTTON buttons[3] = {};
        UINT count = 0;
        if (!to.email.empty())
        {
            dialog.draft = L"mailto:" + wide(to.email) + L"?subject=" + encode("Crash report - " + to.product) + L"&body=" + encode(summary);
            body += L"\n\nTo help, open the draft for " + wide(to.email) + L". Review it, then press Send in your email app.";
            buttons[count++] = { draft_button, L"Open email draft" };
        }
        buttons[count++] = { copy_button, L"Copy short report" };
        if (!dialog.folder.empty()) buttons[count++] = { folder_button, L"Open report folder" };
        TASKDIALOGCONFIG config = {};
        config.cbSize = sizeof(config);
        config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
        config.pszWindowTitle = L"Crash report";
        config.pszMainInstruction = to.product == "Spartan" ? L"We're sorry. Spartan crashed." : L"We're sorry. The game crashed.";
        config.pszContent = body.c_str();
        config.pszFooter = L"Nothing has been sent.";
        config.pszExpandedInformation = dialog.preview.c_str();
        config.pszExpandedControlText = L"Hide short report";
        config.pszCollapsedControlText = L"Preview short report";
        config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
        config.nDefaultButton = IDCLOSE;
        config.cButtons = count;
        config.pButtons = buttons;
        config.pfCallback = action;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&dialog);
        if (FAILED(TaskDialogIndirect(&config, nullptr, nullptr, nullptr)))
        {
            const auto message = std::wstring(config.pszMainInstruction) + L"\n\n" + dialog.preview + L"\n\n" + dialog.folder;
            MessageBoxW(nullptr, message.c_str(), config.pszWindowTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
    }
}
