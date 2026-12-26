/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

// the msvc secure crt functions the engine uses, implemented on top of posix everywhere else
#if !defined(_WIN32)

//= INCLUDES =======
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
//==================

#ifndef _TRUNCATE
#define _TRUNCATE (static_cast<size_t>(-1))
#endif

// spelled exactly like dxc's WinAdapter.h so including both is not a redefinition
#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof(*(a)))
#endif

using errno_t = int;

inline errno_t strncpy_s(char* destination, size_t destination_size, const char* source, size_t count)
{
    if (!destination || destination_size == 0)
    {
        return EINVAL;
    }

    if (!source)
    {
        destination[0] = '\0';
        return EINVAL;
    }

    size_t length = strnlen(source, count == _TRUNCATE ? destination_size - 1 : count);
    if (length >= destination_size)
    {
        length = destination_size - 1;
    }
    memcpy(destination, source, length);
    destination[length] = '\0';
    return 0;
}

template<size_t size>
inline errno_t strncpy_s(char (&destination)[size], const char* source, size_t count)
{
    return strncpy_s(destination, size, source, count);
}

inline errno_t strcpy_s(char* destination, size_t destination_size, const char* source)
{
    return strncpy_s(destination, destination_size, source, _TRUNCATE);
}

template<size_t size>
inline errno_t strcpy_s(char (&destination)[size], const char* source)
{
    return strncpy_s(destination, size, source, _TRUNCATE);
}

inline int sprintf_s(char* buffer, size_t buffer_size, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int result = vsnprintf(buffer, buffer_size, format, arguments);
    va_end(arguments);
    return result;
}

template<size_t size>
inline int sprintf_s(char (&buffer)[size], const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int result = vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}

// numeric formats only, msvc also takes a buffer size after every %s, %c and %[
inline int sscanf_s(const char* text, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int result = vsscanf(text, format, arguments);
    va_end(arguments);
    return result;
}

inline errno_t fopen_s(FILE** file, const char* path, const char* mode)
{
    if (!file)
    {
        return EINVAL;
    }

    *file = fopen(path, mode);
    return *file ? 0 : errno;
}

inline errno_t localtime_s(tm* result, const time_t* time)
{
    return localtime_r(time, result) ? 0 : EINVAL;
}

inline errno_t gmtime_s(tm* result, const time_t* time)
{
    return gmtime_r(time, result) ? 0 : EINVAL;
}

inline char* strtok_s(char* text, const char* delimiters, char** context)
{
    return strtok_r(text, delimiters, context);
}

// the caller frees the copy, like msvc
inline errno_t _dupenv_s(char** buffer, size_t* size, const char* name)
{
    const char* value = getenv(name);
    *buffer = value ? strdup(value) : nullptr;
    if (size)
    {
        *size = value ? strlen(value) + 1 : 0;
    }
    return 0;
}

// msvc removes the variable when the value is empty
inline errno_t _putenv_s(const char* name, const char* value)
{
    return (value && value[0]) ? setenv(name, value, 1) : unsetenv(name);
}

// unlike realpath, msvc does not require the path to exist, so join it with the working directory
inline char* _fullpath(char* absolute, const char* relative, size_t size)
{
    if (!absolute || !relative || size == 0)
    {
        return nullptr;
    }

    if (relative[0] == '/')
    {
        return snprintf(absolute, size, "%s", relative) < static_cast<int>(size) ? absolute : nullptr;
    }

    char directory[4096];
    if (!getcwd(directory, sizeof(directory)))
    {
        return nullptr;
    }
    return snprintf(absolute, size, "%s/%s", directory, relative) < static_cast<int>(size) ? absolute : nullptr;
}

inline int _stricmp(const char* a, const char* b)
{
    return strcasecmp(a, b);
}

inline int _strnicmp(const char* a, const char* b, size_t count)
{
    return strncasecmp(a, b, count);
}

#endif

//= INCLUDES ===
#include <atomic>
#include <memory>
#include <mutex>
//==============

namespace spartan
{
    // libc++ has no std::atomic<std::shared_ptr>, a lock behind the same load/store interface stands in there
    #if defined(__cpp_lib_atomic_shared_ptr)
    template<typename T>
    using atomic_shared_ptr = std::atomic<std::shared_ptr<T>>;
    #else
    template<typename T>
    class atomic_shared_ptr
    {
    public:
        std::shared_ptr<T> load(std::memory_order = std::memory_order_seq_cst) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_value;
        }

        void store(std::shared_ptr<T> value, std::memory_order = std::memory_order_seq_cst)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_value = std::move(value);
        }

    private:
        mutable std::mutex m_mutex;
        std::shared_ptr<T> m_value;
    };
    #endif
}
