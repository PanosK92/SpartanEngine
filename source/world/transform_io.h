/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <charconv>
#include <cmath>
#include <cstring>
#include <sstream>

namespace spartan
{
    // Parse space-separated entity and instance transforms directly from the XML
    // buffer. Keep stream parsing for legacy formats and platforms without float
    // from_chars. Callers loading matrices must reject incomplete transforms.
    template<typename... Values>
    bool read_transform(const char* text, Values&... values)
    {
        if (!*text) return false;
        const char* cursor = text;
        const char* end = text + std::strlen(text);
        auto read = [&](auto& value)
        {
            if constexpr (requires { std::from_chars(cursor, end, value); })
            {
                while (cursor != end && *cursor == ' ') ++cursor;
                const auto result = std::from_chars(cursor, end, value);
                cursor = result.ptr;
                return result.ec == std::errc{} && std::isfinite(value);
            }
            return false;
        };
        if ((read(values) && ...)) return true;
        std::istringstream stream(text);
        return !(stream >> ... >> values).fail();
    }
}
