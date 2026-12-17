/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#if defined(_WIN32)
#include <Windows.h>
#include <DbgHelp.h>
#include <Psapi.h>
#include <string>
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "psapi.lib")

namespace spartan::crash_report
{
#if defined(_M_X64) || defined(__x86_64__)
    namespace stack_detail
    {
        template<typename T>
        inline bool read(HANDLE process, DWORD64 address, T& value)
        {
            SIZE_T bytes = 0;
            return ReadProcessMemory(process, reinterpret_cast<const void*>(address), &value, sizeof(T), &bytes) && bytes == sizeof(T);
        }

        inline bool headers(HANDLE process, DWORD64 base, IMAGE_NT_HEADERS64& nt)
        {
            IMAGE_DOS_HEADER dos = {};
            return base && read(process, base, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
                dos.e_lfanew > 0 && dos.e_lfanew <= 0x100000 && read(process, base + dos.e_lfanew, nt) &&
                nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
                nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && nt.OptionalHeader.SizeOfImage;
        }

        inline DWORD64 CALLBACK image_base(HANDLE process, DWORD64 pc)
        {
            MEMORY_BASIC_INFORMATION page = {};
            constexpr DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
            if (!VirtualQueryEx(process, reinterpret_cast<const void*>(pc), &page, sizeof(page)) ||
                page.Type != MEM_IMAGE || page.State != MEM_COMMIT || !(page.Protect & executable))
                return 0;
            return reinterpret_cast<DWORD64>(page.AllocationBase);
        }

        // Read the sorted x64 exception directory in place. This also lets the
        // walker cross system DLLs without opening images, PDBs or symbol paths.
        inline PVOID CALLBACK function_table(HANDLE process, DWORD64 pc)
        {
            const DWORD64 base = image_base(process, pc);
            IMAGE_NT_HEADERS64 nt = {};
            if (!headers(process, base, nt) || nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION)
                return nullptr;
            const auto& table = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
            const DWORD size = nt.OptionalHeader.SizeOfImage;
            if (!table.VirtualAddress || table.VirtualAddress >= size || table.Size > size - table.VirtualAddress)
                return nullptr;

            static thread_local RUNTIME_FUNCTION entry;
            size_t first = 0, last = table.Size / sizeof(entry);
            while (first < last)
            {
                const size_t mid = (first + last) / 2;
                if (!read(process, base + table.VirtualAddress + mid * sizeof(entry), entry))
                    return nullptr;
                if (pc - base < entry.BeginAddress)
                    last = mid;
                else if (pc - base >= entry.EndAddress)
                    first = mid + 1;
                else
                    return entry.EndAddress <= size && entry.UnwindData < size ? &entry : nullptr;
            }
            return nullptr;
        }

        inline BOOL CALLBACK read_memory(HANDLE process, DWORD64 address, PVOID out, DWORD size, LPDWORD count)
        {
            SIZE_T bytes = 0;
            const BOOL ok = ReadProcessMemory(process, reinterpret_cast<const void*>(address), out, size, &bytes);
            if (count) *count = static_cast<DWORD>(bytes);
            return ok && bytes == size;
        }

        inline int advance(HANDLE process, DWORD thread_id, STACKFRAME64& frame, CONTEXT& context)
        {
            // With an explicit reader the thread ID serves as an opaque token.
            const HANDLE thread = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(thread_id));
#if defined(_MSC_VER)
            __try
            {
#endif
                return StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context,
                    read_memory, function_table, image_base, nullptr) != FALSE;
#if defined(_MSC_VER)
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
#endif
        }
    }
#endif

    // Call only on the reporter's single DbgHelp thread, after the dump writer.
    // The only fields are the PE timestamp, image size and main-image RVAs.
    inline std::string capture_stack(HANDLE process, DWORD thread_id, CONTEXT context) noexcept
    {
#if defined(_M_X64) || defined(__x86_64__)
        try
        {
            HMODULE app = nullptr;
            DWORD needed = 0;
            if (!process || !thread_id || !context.Rip || !context.Rsp ||
                !EnumProcessModules(process, &app, sizeof(app), &needed) || needed < sizeof(app))
                return {};

            // The helper was launched from the same executable. Check the
            // remote build before accepting frames, regardless of ASLR.
            const DWORD64 base = reinterpret_cast<DWORD64>(app);
            IMAGE_NT_HEADERS64 remote = {}, local = {};
            if (!stack_detail::headers(process, base, remote) ||
                !stack_detail::headers(GetCurrentProcess(), reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr)), local) ||
                remote.FileHeader.TimeDateStamp != local.FileHeader.TimeDateStamp ||
                remote.OptionalHeader.SizeOfImage != local.OptionalHeader.SizeOfImage)
                return {};

            STACKFRAME64 frame = {};
            frame.AddrPC = { context.Rip, 0, AddrModeFlat };
            frame.AddrStack = { context.Rsp, 0, AddrModeFlat };
            frame.AddrFrame = { context.Rbp, 0, AddrModeFlat };
            std::string result;
            auto hex = [&result](DWORD value)
            {
                for (int shift = 28; shift >= 0; shift -= 4)
                    result += "0123456789ABCDEF"[(value >> shift) & 15];
            };
            DWORD64 last_pc = 0, last_sp = 0;
            for (int i = 0, count = 0; i < 64 && count < 24; ++i)
            {
                const DWORD64 pc = frame.AddrPC.Offset;
                const DWORD64 sp = frame.AddrStack.Offset;
                if (!pc || !sp || sp < last_sp) break;
                // The first call can return the seeded frame again.
                if (pc == last_pc && sp == last_sp)
                {
                    if (i > 1) break;
                }
                else if (pc >= base && pc - base < remote.OptionalHeader.SizeOfImage && stack_detail::image_base(process, pc) == base)
                {
                    if (count++ == 0)
                    {
                        hex(remote.FileHeader.TimeDateStamp);
                        result += ':';
                        hex(remote.OptionalHeader.SizeOfImage);
                        result += ':';
                    }
                    else result += ',';
                    hex(static_cast<DWORD>(pc - base));
                }
                last_pc = pc;
                last_sp = sp;
                const int next = stack_detail::advance(process, thread_id, frame, context);
                if (next < 0 || (!next && i == 0)) return {};
                if (!next) break;
            }
            return result;
        }
        catch (...) { return {}; }
#else
        return {};
#endif
    }
}
#endif
