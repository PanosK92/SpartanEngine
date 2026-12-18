/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

// Runs only in the Windows helper, after releasing the failed process.
// No renderer, engine logging, uploads, or dependency on a working game UI.
#include "../core/game_manifest.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include "error_handler.h"
#include "../core/settings.h"
#include "crash_draft.h"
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
    inline Contact contact(bool packaged)
    {
        Contact result;
        std::wstring exe(32768, L'\0');
        exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
        const auto manifest = std::filesystem::path(exe).parent_path() / "game.xml";
        pugi::xml_document doc;
        if (packaged && GetFileAttributesW(manifest.c_str()) != INVALID_FILE_ATTRIBUTES)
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
        std::filesystem::path file;
        std::filesystem::path settings;
        std::wstring email, subject, body, mailto, preview;
        bool can_attach = false;
    };
    enum { checks_button = 101, draft_button, copy_button, file_button };

    // Select the exact file in Explorer, even if the folder has older dumps.
    inline bool reveal(HWND window, const std::filesystem::path& file)
    {
        if (file.empty()) return false;
        std::error_code error;
        if (std::filesystem::is_regular_file(file, error))
        {
            const std::wstring args = L"/select,\"" + file.wstring() + L"\"";
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL)) > 32)
                return true;
        }
        const auto folder = file.parent_path();
        return !folder.empty() && reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }

    inline void set_text(HWND window, TASKDIALOG_ELEMENTS element, const wchar_t* text)
    {
        SendMessageW(window, TDM_SET_ELEMENT_TEXT, element, reinterpret_cast<LPARAM>(text));
    }

    inline void compose(HWND window, const Dialog& dialog)
    {
        if (dialog.can_attach)
        {
            const auto result = open_draft(window, dialog.email, dialog.subject, dialog.body, dialog.file.wstring());
            if (result == DraftResult::reviewed)
            {
                set_text(window, TDE_FOOTER, L"Thank you for helping. You can close this window.");
                return;
            }
            if (result == DraftResult::cancelled)
            {
                set_text(window, TDE_FOOTER, L"Email cancelled. You can try again or close this window.");
                return;
            }
        }
        // mailto cannot carry an attachment. Keep the file and instructions
        // beside the draft so a webmail user can finish the same report.
        const bool opened = reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", dialog.mailto.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
        std::wstring instructions = opened ? L"Your email app opened a draft." : L"Write an email to " + dialog.email + L".";
        if (dialog.can_attach)
        {
            instructions += L"\n\nThe file isn't attached yet. ";
            if (reveal(window, dialog.file))
                instructions += L"Drag " + dialog.file.filename().wstring() + L" from the folder into your email.";
            else
                instructions += L"Use the paperclip in your email app and choose the file listed under report details.";
            instructions += L" Check the attachment before you send it.";
        }
        else if (!opened)
        {
            instructions += L" Choose Copy report below and paste it into the message.";
        }
        set_text(window, TDE_FOOTER, instructions.c_str());
    }

    inline HRESULT CALLBACK action(HWND window, UINT message, WPARAM button, LPARAM, LONG_PTR data)
    {
        if (message != TDN_BUTTON_CLICKED || button == IDCANCEL || button == IDCLOSE) return S_OK;
        const auto& dialog = *reinterpret_cast<const Dialog*>(data);
        try
        {
            if (button == checks_button)
            {
                if (Settings::RequestGpuDiagnostics())
                {
                    SendMessageW(window, TDM_ENABLE_BUTTON, checks_button, FALSE);
                    set_text(window, TDE_MAIN_INSTRUCTION, L"You're ready to try again.");
                    set_text(window, TDE_CONTENT, L"1. Close this window and start the game again.\n"
                        L"2. Try doing what you did just before the crash.\n"
                        L"3. If it crashes again, use the new window to share the log.\n\n"
                        L"The extra checks may slow down the game. They turn off after that session.");
                }
                else
                {
                    reveal(window, dialog.settings);
                    set_text(window, TDE_FOOTER, L"We couldn't turn on the checks. Open the help below for manual steps, or share today's report.");
                }
            }
            else if (button == draft_button) compose(window, dialog);
            else if (button == copy_button)
                set_text(window, TDE_FOOTER, copy_text(window, dialog.preview) ? L"Report copied. Paste it into your message." : L"Couldn't copy the report. Please try again.");
            else if (button == file_button)
                set_text(window, TDE_FOOTER, reveal(window, dialog.file) ? L"Check the file before sharing it. It may contain personal information." : L"Couldn't open the folder. See the file location below.");
        }
        catch (...)
        {
            set_text(window, TDE_FOOTER, L"That didn't work. You can still copy the report or close this window.");
        }
        return S_FALSE;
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

    inline void show(int category, DWORD code, const std::string& stack, const wchar_t* file, bool dump, const char* settings, bool diagnostics)
    {
        const bool gpu = category == static_cast<int>(ErrorCategory::DeviceLost) || category == static_cast<int>(ErrorCategory::GraphicsApi);
        const bool retry = gpu && !diagnostics;
        const Contact to = contact(std::string_view(settings) != "settings/editor.xml");
        const std::string subject = (gpu ? "Graphics issue - " : "Crash report - ") + to.product;
        const std::string summary = to.product + "\r\n" + version::c_str() + "\r\n" + failure(category, code) +
            (gpu ? diagnostics ? "\r\nExtra graphics checks on" : "\r\nExtra graphics checks off" : "") +
            (stack.empty() ? "" : "\r\nImage stamp, size and frame offsets (hex): " + stack);
        Dialog dialog;
        dialog.email = wide(to.email);
        dialog.preview = wide(summary);
        dialog.subject = wide(subject);
        std::error_code error;
        dialog.settings = std::filesystem::absolute(settings, error);
        if (file && *file)
        {
            dialog.file = std::filesystem::absolute(file, error);
            const auto bytes = std::filesystem::file_size(dialog.file, error);
            if (error || bytes == 0) dialog.file.clear();
            // Do not hand a full memory dump to a mail client if creation
            // of the small, shareable dump failed.
            else dialog.can_attach = !dump || bytes <= 16u * 1024 * 1024;
        }
        const std::wstring title = wide(to.product);
        const std::wstring heading = gpu ? L"The graphics stopped working." : L"We're sorry. " + title + L" closed unexpectedly.";
        std::wstring body;
        if (retry)
        {
            body = L"You didn't do anything wrong. We need a little more detail to find out what happened.\n\n"
                   L"Turn on extra checks, reopen the game and try the same thing again. If it crashes, the next window will help you share the log.";
        }
        else if (gpu)
        {
            body = L"Thanks for trying again. We asked the game to record extra details this time.";
        }
        else if (category == static_cast<int>(ErrorCategory::GraphicsMemory))
            body = L"The game ran out of graphics memory. Try lowering the graphics settings next time.";
        else if (category == static_cast<int>(ErrorCategory::SystemMemory))
            body = L"The computer ran low on memory. Try closing other apps before starting the game again.";

        const std::wstring kind = dump ? L"crash dump" : gpu ? L"graphics log" : L"report";
        if (!body.empty()) body += L"\n\n";
        if (dialog.file.empty())
            body += L"We couldn't save a file. You can still share a short report.";
        else if (!dialog.can_attach)
            body += L"We saved a large crash dump on this computer. It's too big for email, so the draft will only contain a short report.";
        else
            body += L"We saved a " + kind + L" to help the developer find the problem. It may contain personal information.";

        TASKDIALOG_BUTTON buttons[4] = {};
        UINT count = 0;
        if (retry)
            buttons[count++] = { checks_button, L"Turn on extra checks for one session\nThe game may run more slowly next time." };
        std::wstring draft_label;
        if (!to.email.empty())
        {
            const std::string message = "What I was doing just before the crash:\r\n\r\n\r\n" + summary;
            dialog.body = wide(message);
            dialog.mailto = L"mailto:" + dialog.email + L"?subject=" + encode(subject) + L"&body=" + encode(message);
            draft_label = dialog.can_attach ? L"Prepare email with " + kind : L"Prepare email with short report";
            draft_label += L"\nReview it before sending to " + dialog.email;
            buttons[count++] = { draft_button, draft_label.c_str() };
        }
        else if (dialog.can_attach)
            body += L" Choose Show file to find it and attach it to a message to the developer.";
        if (!dialog.file.empty()) buttons[count++] = { file_button, L"Show file in folder" };
        buttons[count++] = { copy_button, L"Copy report" };

        std::wstring details;
        if (retry)
        {
            details = L"If the button doesn't work, open this file in Notepad:\n" + dialog.settings.wstring() +
                L"\n\nChange false to true for debug_validation_layer, debug_breadcrumbs and debug_log_to_file. "
                L"Save and restart the game. Try the same steps. If it crashes again, share the new log from the next window. "
                L"After you close the game, change these settings back to their previous values.\n\n";
        }
        if (!dialog.file.empty()) details += L"Saved file:\n" + dialog.file.wstring() + L"\n\n";
        details += dialog.preview;
        TASKDIALOGCONFIG config = {};
        config.cbSize = sizeof(config);
        config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_USE_COMMAND_LINKS;
        config.cxWidth = 300;
        config.pszWindowTitle = title.c_str();
        config.pszMainInstruction = heading.c_str();
        config.pszContent = body.c_str();
        config.pszFooter = L"Nothing is sent automatically.";
        config.pszExpandedInformation = details.c_str();
        config.pszExpandedControlText = L"Hide details";
        config.pszCollapsedControlText = retry ? L"Manual steps and report details" : L"Show report details";
        config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
        config.nDefaultButton = IDCLOSE;
        config.cButtons = count;
        config.pButtons = buttons;
        config.pfCallback = action;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&dialog);
        if (FAILED(TaskDialogIndirect(&config, nullptr, nullptr, nullptr)))
        {
            const auto message = heading + L"\n\n" + body + L"\n\n" + details;
            MessageBoxW(nullptr, message.c_str(), title.c_str(), MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
    }
}
