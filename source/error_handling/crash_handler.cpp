/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "crash_handler.h"
#include <exception>
#include <csignal>
#include <cstdlib>
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <atomic>
#include <cstdio>
#include <cstring>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
#include <Windows.h>
#include <DbgHelp.h>
#include <crtdbg.h>
#include "crash_report.h"
#include "crash_stack.h"
#pragma comment(lib, "dbghelp.lib")

namespace spartan
{
    namespace
    {
        constexpr DWORD termination_exception = 0xE0000001;
        constexpr size_t path_capacity = 32768;
        struct CrashContext
        {
            EXCEPTION_RECORD exception;
            CONTEXT registers;
            char reason[512];
            char settings[64];
            char log[128];
            bool diagnostics;
        };

        // Fixed storage: the faulting thread must not use engine allocation, logging, or locks.
        CrashContext crash = {};
        wchar_t executable[path_capacity] = {};
        wchar_t reporter_command[path_capacity + 256] = {};
        volatile LONG reporting_thread = 0;
        volatile LONG interactive = 1;
        thread_local char termination_reason[512] = {};

        void event_name(wchar_t (&name)[96], DWORD pid, DWORD tid)
        {
            swprintf_s(name, L"Local\\SpartanReportReady_%lu_%lu", pid, tid);
        }

        // Keep the original context available until the helper finishes
        // collecting diagnostics. Never wait on the player's email decision.
        bool start_reporter(DWORD thread_id, int category = -1, int log_kind = 0)
        {
            const DWORD pid = GetCurrentProcessId();
            const LONG show = InterlockedCompareExchange(&interactive, 0, 0);
            strcpy_s(crash.settings, Settings::GetFilePath());
            swprintf_s(reporter_command, L"\"%s\" --spartan-crash-report %lu %lu %llu %ld %d %d", executable,
                pid, thread_id, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&crash)), show, category, log_kind);
            wchar_t name[96];
            event_name(name, pid, thread_id);
            HANDLE ready = show ? CreateEventW(nullptr, TRUE, FALSE, name) : nullptr;
            STARTUPINFOW startup = {};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION process = {};
            const bool launched = CreateProcessW(executable, reporter_command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                nullptr, nullptr, &startup, &process) != FALSE;
            if (launched)
            {
                CloseHandle(process.hThread);
                const HANDLE handles[] = { process.hProcess, ready };
                WaitForMultipleObjects(ready ? 2 : 1, handles, FALSE, 120000);
                CloseHandle(process.hProcess);
            }
            if (ready) CloseHandle(ready);
            return launched;
        }

        LONG WINAPI on_exception(EXCEPTION_POINTERS* exception)
        {
            const DWORD thread_id = GetCurrentThreadId();
            const LONG owner = InterlockedCompareExchange(&reporting_thread, static_cast<LONG>(thread_id), 0);
            if (owner != 0)
            {
                if (static_cast<DWORD>(owner) == thread_id)
                    TerminateProcess(GetCurrentProcess(), exception->ExceptionRecord->ExceptionCode);
                // Keep another faulting thread alive so the first reporter can capture it too.
                Sleep(INFINITE);
                return EXCEPTION_EXECUTE_HANDLER;
            }

            crash.exception = *exception->ExceptionRecord;
            crash.exception.ExceptionRecord = nullptr;
            crash.registers = *exception->ContextRecord;
            strcpy_s(crash.reason, termination_reason[0] ? termination_reason : "Unhandled native exception");

            if (!start_reporter(thread_id) && InterlockedCompareExchange(&interactive, 0, 0))
            {
                MessageBoxW(nullptr, L"The engine crashed, but the crash reporter could not start. No crash dump was saved.",
                    L"Engine crashed", MB_OK | MB_ICONERROR | MB_TOPMOST);
            }
            TerminateProcess(GetCurrentProcess(), crash.exception.ExceptionCode);
            return EXCEPTION_EXECUTE_HANDLER;
        }

        void report_current_exception(const char* reason)
        {
            // std::terminate has no native fault context. Capture its current stack and label it explicitly.
            try
            {
                if (std::exception_ptr current = std::current_exception())
                    std::rethrow_exception(current);
            }
            catch (const std::exception& error) { CrashHandler::Terminate(error.what()); }
            catch (...) { reason = "Unhandled non-standard C++ exception"; }
            CrashHandler::Terminate(reason);
        }

        void on_terminate()
        {
            report_current_exception("std::terminate called without an active C++ exception");
        }

        bool create_directory(const wchar_t* directory)
        {
            return CreateDirectoryW(directory, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
        }

        // A full memory dump is as large as the process, tens of GB with a big world loaded. It is written only
        // when this environment variable is set, the default holds stacks, locals and the heap they point to.
        constexpr wchar_t full_dump_variable[] = L"SPARTAN_FULL_CRASH_DUMP";
        constexpr size_t dumps_kept = 2;
        constexpr ULONGLONG full_dump_min_free_bytes = 128ull * 1024 * 1024 * 1024;
        constexpr ULONGLONG dump_max_age = 7ull * 24 * 60 * 60 * 10000000; // in filetime ticks

        bool expired(const FILETIME& written)
        {
            FILETIME now = {};
            GetSystemTimeAsFileTime(&now);
            const ULONGLONG now_ticks     = (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
            const ULONGLONG written_ticks = (static_cast<ULONGLONG>(written.dwHighDateTime) << 32) | written.dwLowDateTime;
            return now_ticks > written_ticks && now_ticks - written_ticks > dump_max_age;
        }

        // Only our primary crash_YYYYMMDD_HHMMSS_mmm_pid.dmp files compete for
        // retention. Other applications can use this directory, especially in TEMP.
        bool primary_dump(const WIN32_FIND_DATAW& data)
        {
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
                return false;
            const std::wstring_view name(data.cFileName);
            constexpr std::wstring_view pattern = L"crash_########_######_###_";
            if (!name.ends_with(L".dmp") || name.size() < pattern.size() + 5 || name.size() > pattern.size() + 14)
                return false;
            for (size_t i = 0; i < name.size() - 4; ++i)
            {
                const wchar_t c = i < pattern.size() ? pattern[i] : L'#';
                if (c == L'#' ? name[i] < L'0' || name[i] > L'9' : name[i] != c)
                    return false;
            }
            return true;
        }

        bool small_dump_path(wchar_t (&path)[path_capacity], const wchar_t* primary)
        {
            const size_t length = wcslen(primary);
            if (length < 4 || length + 6 >= path_capacity)
                return false;
            wcsncpy_s(path, primary, length - 4);
            return wcscat_s(path, L".small.dmp") == 0;
        }

        void prune_old_dumps(const wchar_t* directory)
        {
            struct DumpFile
            {
                FILETIME written;
                wchar_t name[MAX_PATH];
            };
            DumpFile newest[dumps_kept] = {};
            size_t newest_count = 0;
            wchar_t pattern[path_capacity];
            swprintf_s(pattern, L"%s\\crash_*.dmp", directory);

            // two passes keep this allocation free: find the newest names, then delete everything else
            WIN32_FIND_DATAW data = {};
            HANDLE find = FindFirstFileW(pattern, &data);
            if (find == INVALID_HANDLE_VALUE)
                return;
            do
            {
                if (!primary_dump(data)) continue;
                size_t slot = newest_count < dumps_kept ? newest_count++ : dumps_kept;
                if (slot == dumps_kept)
                {
                    size_t oldest = 0;
                    for (size_t i = 1; i < dumps_kept; ++i)
                        if (CompareFileTime(&newest[i].written, &newest[oldest].written) < 0) oldest = i;
                    if (CompareFileTime(&data.ftLastWriteTime, &newest[oldest].written) <= 0)
                        continue;
                    slot = oldest;
                }
                newest[slot].written = data.ftLastWriteTime;
                wcscpy_s(newest[slot].name, data.cFileName);
            } while (FindNextFileW(find, &data));
            FindClose(find);

            find = FindFirstFileW(pattern, &data);
            if (find == INVALID_HANDLE_VALUE)
                return;
            do
            {
                if (!primary_dump(data)) continue;
                bool keep = false;
                for (size_t i = 0; i < newest_count && !keep; ++i)
                    keep = _wcsicmp(newest[i].name, data.cFileName) == 0;
                if (keep && !expired(data.ftLastWriteTime))
                    continue;
                wchar_t file[path_capacity];
                swprintf_s(file, L"%s\\%s", directory, data.cFileName);
                wchar_t companion[path_capacity];
                if (DeleteFileW(file) && small_dump_path(companion, file))
                    DeleteFileW(companion);
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }

        bool wants_full_dump(const wchar_t* dump_path)
        {
            // the reporter is a child of the crashed process, so it inherits the variable
            wchar_t value[8] = {};
            const DWORD length = GetEnvironmentVariableW(full_dump_variable, value, static_cast<DWORD>(std::size(value)));
            if (length == 0 || value[0] == L'0')
                return false;

            wchar_t directory[path_capacity];
            wcscpy_s(directory, dump_path);
            if (wchar_t* slash = wcsrchr(directory, L'\\')) *slash = L'\0';
            ULARGE_INTEGER free_bytes = {};
            return GetDiskFreeSpaceExW(directory, &free_bytes, nullptr, nullptr) && free_bytes.QuadPart >= full_dump_min_free_bytes;
        }

        // Try beside the executable first, then a user-writable temporary directory.
        HANDLE create_dump_file(wchar_t* path, size_t capacity, DWORD process_id)
        {
            wchar_t directory[path_capacity] = {};
            SYSTEMTIME time = {};
            GetSystemTime(&time);
            for (int attempt = 0; attempt != 2; ++attempt)
            {
                if (attempt == 0)
                {
                    const DWORD length = GetModuleFileNameW(nullptr, directory, static_cast<DWORD>(path_capacity));
                    if (!length || length >= path_capacity)
                        continue;
                    wchar_t* slash = wcsrchr(directory, L'\\');
                    if (!slash) continue;
                    *slash = L'\0';
                }
                else
                {
                    const DWORD length = GetTempPathW(static_cast<DWORD>(path_capacity), directory);
                    if (!length || length >= path_capacity)
                        continue;
                }
                if (wcscat_s(directory, L"\\crashes") != 0 || !create_directory(directory))
                    continue;
                prune_old_dumps(directory);
                swprintf_s(path, capacity, L"%s\\crash_%04u%02u%02u_%02u%02u%02u_%03u_%lu.dmp", directory,
                    time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, process_id);
                HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE)
                    return file;
            }
            return INVALID_HANDLE_VALUE;
        }
    }

    void CrashHandler::InitializeThread()
    {
        ULONG bytes = 64 * 1024;
        SetThreadStackGuarantee(&bytes);
        // MSVC keeps terminate handlers per thread.
        std::set_terminate(on_terminate);
    }

    void CrashHandler::Initialize()
    {
        GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(path_capacity));

        // clean up on every start, otherwise the last dumps stay on disk until the next crash
        {
            static wchar_t directory[path_capacity];
            wcscpy_s(directory, executable);
            if (wchar_t* slash = wcsrchr(directory, L'\\'))
            {
                *slash = L'\0';
                if (wcscat_s(directory, L"\\crashes") == 0)
                    prune_old_dumps(directory);
            }
        }

        InitializeThread();
        SetUnhandledExceptionFilter(on_exception);
        std::signal(SIGABRT, [](int) { report_current_exception("abort() called"); });
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        _set_purecall_handler([] { Terminate("Invalid pure virtual function call"); });
        _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t)
            { Terminate("Invalid C runtime function parameter"); });
    }

    void CrashHandler::SetInteractive(bool enabled)
    {
        InterlockedExchange(&interactive, enabled ? 1 : 0);
    }

    bool CrashHandler::ReportFatal(ErrorCategory category, bool log_saved, bool fallback_file)
    {
        if (!InterlockedCompareExchange(&interactive, 0, 0)) return true;
        const DWORD tid = GetCurrentThreadId();
        if (InterlockedCompareExchange(&reporting_thread, static_cast<LONG>(tid), 0)) return true;
        crash.diagnostics = (cvar_debug_validation_layer.GetValue() || cvar_debug_gpu_assisted_validation.GetValue())
            && cvar_debug_breadcrumbs.GetValue();
        if (log_saved)
            strcpy_s(crash.log, fallback_file ? "error_report.txt" : Log::GetFileName());
        RtlCaptureContext(&crash.registers);
        return start_reporter(tid, static_cast<int>(category), log_saved ? (fallback_file ? 2 : 1) : 0);
    }

    void CrashHandler::Terminate(const char* reason)
    {
        strncpy_s(termination_reason, reason ? reason : "Unknown termination reason", _TRUNCATE);
        __try
        {
            RaiseException(termination_exception, EXCEPTION_NONCONTINUABLE, 0, nullptr);
        }
        __except (on_exception(GetExceptionInformation())) {}
        std::_Exit(EXIT_FAILURE);
    }

    int CrashHandler::RunReporterIfRequested(const char* command_line)
    {
        constexpr char prefix[] = "--spartan-crash-report ";
        if (strncmp(command_line, prefix, sizeof(prefix) - 1) != 0)
            return -1;
        DWORD process_id = 0, thread_id = 0;
        unsigned long long address = 0;
        unsigned int show_dialog = 0;
        int category = -1, log_kind = 0;
        if (sscanf_s(command_line + sizeof(prefix) - 1, "%lu %lu %llu %u %d %d",
            &process_id, &thread_id, &address, &show_dialog, &category, &log_kind) != 6)
            return 1;

        HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, process_id);
        CrashContext context = {};
        SIZE_T read = 0;
        const bool context_read = process && ReadProcessMemory(process, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)),
            &context, sizeof(context), &read) && read == sizeof(context);
        DWORD error = context_read ? ERROR_SUCCESS : GetLastError();
        auto finish = [&](const wchar_t* file, bool dump)
        {
            const std::string stack = show_dialog && context_read ? crash_report::capture_stack(process, thread_id, context.registers) : "";
            if (process) CloseHandle(process);
            if (!show_dialog) return;

            wchar_t name[96];
            event_name(name, process_id, thread_id);
            if (HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, name))
            {
                SetEvent(ready);
                CloseHandle(ready);
            }
            const char* settings = context_read ? context.settings : Settings::GetFilePath();
            try { crash_report::show(category, context.exception.ExceptionCode, stack, file, dump, settings, context_read && context.diagnostics); }
            catch (...)
            {
                MessageBoxW(nullptr, file ? file : L"No file was saved.", L"Crash report", MB_OK | MB_ICONERROR);
            }
        };
        if (category >= 0)
        {
            // Fatal GPU and memory failures have already logged diagnostics.
            // Don't allocate a second, potentially multi-gigabyte dump.
            const char* log = context_read && context.log[0] ? context.log : log_kind == 2 ? "error_report.txt" : Log::GetFileName();
            const std::wstring path = crash_report::wide(log);
            finish(log_kind ? path.c_str() : nullptr, false);
            return 0;
        }
        wchar_t dump_path[path_capacity] = {};
        HANDLE file = create_dump_file(dump_path, path_capacity, process_id);
        bool saved = false;
        bool full_memory = false;
        bool stack_dump = false;
        wchar_t small_path[path_capacity] = {};
        bool small_saved = false;
        if (file != INVALID_HANDLE_VALUE && context_read)
        {
            EXCEPTION_POINTERS pointers = { &context.exception, &context.registers };
            MINIDUMP_EXCEPTION_INFORMATION info = { thread_id, &pointers, FALSE };
            // Private read write memory is left out on purpose, it covers the whole heap and is as large as a full dump.
            full_memory = wants_full_dump(dump_path);
            const MINIDUMP_TYPE memory_flags = full_memory ? MiniDumpWithFullMemory :
                static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithDataSegs);
            const MINIDUMP_TYPE flags = static_cast<MINIDUMP_TYPE>(memory_flags | MiniDumpWithFullMemoryInfo |
                MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpIgnoreInaccessibleMemory);
            saved = MiniDumpWriteDump(process, process_id, file, flags, &info, nullptr, nullptr) != FALSE;
            if (!saved)
            {
                // A large dump can exceed the writer's limits. Drop the partial
                // contents before retrying with just the threads, stacks and modules.
                LARGE_INTEGER start = {};
                if (SetFilePointerEx(file, start, nullptr, FILE_BEGIN) && SetEndOfFile(file))
                    stack_dump = MiniDumpWriteDump(process, process_id, file, MiniDumpNormal, &info, nullptr, nullptr) != FALSE;
                saved = stack_dump;
                if (!saved) error = GetLastError();
            }
            // Keep the local debugging dump intact. The optional email needs
            // just the matching exception, module list and thread stacks.
            if (saved && show_dialog && !stack_dump && small_dump_path(small_path, dump_path))
            {
                HANDLE attachment = CreateFileW(small_path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (attachment != INVALID_HANDLE_VALUE)
                {
                    small_saved = MiniDumpWriteDump(process, process_id, attachment, MiniDumpNormal, &info, nullptr, nullptr) != FALSE;
                    CloseHandle(attachment);
                    if (!small_saved) DeleteFileW(small_path);
                }
            }
        }
        else if (file == INVALID_HANDLE_VALUE)
        {
            error = GetLastError();
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (!saved && file != INVALID_HANDLE_VALUE) DeleteFileW(dump_path);

        // A companion report is readable without a debugger and identifies the matching binary/symbols.
        char report[2048];
        context.reason[sizeof(context.reason) - 1] = '\0';
        snprintf(report, sizeof(report), "Engine crash\nBuild: %s %s\nProcess: %lu\nThread: %lu\nException: 0x%08lx\nAddress: %p\nReason: %s\nDump saved: %s\nWindows error: 0x%08lx\nOpen the .dmp with the matching executable and PDB in Visual Studio or WinDbg.\n",
            __DATE__, __TIME__, process_id, thread_id, context.exception.ExceptionCode, context.exception.ExceptionAddress,
            context_read ? context.reason : "Could not read the crashing process", saved ? (stack_dump ? "yes (stacks)" : full_memory ? "yes (full memory)" : "yes (stacks and referenced memory, set SPARTAN_FULL_CRASH_DUMP=1 for everything)") : "no", error);
        bool report_saved = false;
        wchar_t report_path[path_capacity] = {};
        if (dump_path[0])
        {
            wcscpy_s(report_path, dump_path);
            wchar_t* extension = wcsrchr(report_path, L'.');
            if (extension) wcscpy_s(extension, 5, L".txt");
            HANDLE report_file = CreateFileW(report_path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (report_file != INVALID_HANDLE_VALUE)
            {
                DWORD written = 0;
                const DWORD length = static_cast<DWORD>(strlen(report));
                report_saved = WriteFile(report_file, report, length, &written, nullptr) && written == length;
                CloseHandle(report_file);
            }
        }
        finish(small_saved ? small_path : saved ? dump_path : report_saved ? report_path : nullptr, saved);
        return saved ? 0 : 1;
    }
}
#elif !defined(__EMSCRIPTEN__)
namespace spartan
{
    namespace
    {
        std::atomic_flag crash_handler_dumping = ATOMIC_FLAG_INIT;

        void crash_handler_write_str(const char* text)
        {
            if (!text)
            {
                return;
            }
            const ssize_t ignored = write(STDERR_FILENO, text, strlen(text));
            (void)ignored;
        }

        const char* crash_handler_signal_name(int sig)
        {
            switch (sig)
            {
                case SIGABRT: return "SIGABRT";
                case SIGSEGV: return "SIGSEGV";
                case SIGBUS:  return "SIGBUS";
                case SIGILL:  return "SIGILL";
                case SIGFPE:  return "SIGFPE";
                case SIGTRAP: return "SIGTRAP";
                default:      return "UNKNOWN";
            }
        }

        void crash_handler_dump_backtrace()
        {
            void* frames[64];
            const int count = backtrace(frames, 64);
            crash_handler_write_str("--- Native backtrace ---\n");
            if (count > 0)
            {
                backtrace_symbols_fd(frames, count, STDERR_FILENO);
            }
            crash_handler_write_str("--- End backtrace ---\n");
        }

        void crash_handler_on_signal(int sig)
        {
            if (!crash_handler_dumping.test_and_set())
            {
                crash_handler_write_str("Engine received fatal signal: ");
                crash_handler_write_str(crash_handler_signal_name(sig));
                crash_handler_write_str("\n");
                crash_handler_dump_backtrace();
            }
            // SA_RESETHAND restored the default disposition; re-raising preserves the OS crash report and signal exit code.
            raise(sig);
        }

        void crash_handler_on_terminate()
        {
            if (std::exception_ptr ex = std::current_exception())
            {
                try
                {
                    std::rethrow_exception(ex);
                }
                catch (const std::exception& error)
                {
                    CrashHandler::Terminate(error.what());
                }
                catch (...)
                {
                    CrashHandler::Terminate("Unhandled non-std C++ exception");
                }
            }
            CrashHandler::Terminate("std::terminate() called without active exception");
        }
    }

    void CrashHandler::Initialize()
    {
        std::set_terminate(crash_handler_on_terminate);

        struct sigaction action = {};
        action.sa_handler = crash_handler_on_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESETHAND;
        for (int sig : { SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP })
        {
            sigaction(sig, &action, nullptr);
        }
    }

    void CrashHandler::InitializeThread() {}
    void CrashHandler::SetInteractive(bool) {}
    int CrashHandler::RunReporterIfRequested(const char*) { return -1; }

    void CrashHandler::Terminate(const char* reason)
    {
        if (!crash_handler_dumping.test_and_set())
        {
            fprintf(stderr, "Engine crashed: %s\n", reason ? reason : "unknown reason");
            fflush(stderr);
            crash_handler_dump_backtrace();
        }
        std::signal(SIGABRT, SIG_DFL);
        std::abort();
    }
}
#else
namespace spartan
{
    void CrashHandler::Initialize() { std::set_terminate([] { Terminate("Unhandled C++ exception"); }); }
    void CrashHandler::InitializeThread() {}
    void CrashHandler::SetInteractive(bool) {}
    int CrashHandler::RunReporterIfRequested(const char*) { return -1; }
    void CrashHandler::Terminate(const char* reason)
    {
        fprintf(stderr, "Engine crashed: %s\n", reason ? reason : "unknown reason");
        std::abort();
    }
}
#endif
