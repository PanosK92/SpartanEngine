/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================
#include "pch.h"
#include "luau.h"
#include <cmath>
#include <cerrno>
#include <system_error>
//==============================

namespace spartan::scripting
{
    namespace
    {
        int do_file(lua_State* L)
        {
            lua_settop(L, 1);
            if (luau::load_file(L, luaL_checkstring(L, 1)) != 0)
                lua_error(L);
            lua_call(L, 0, LUA_MULTRET);
            return lua_gettop(L) - 1;
        }

        int math_atan(lua_State* L)
        {
            const double y = luaL_checknumber(L, 1);
            lua_pushnumber(L, std::atan2(y, luaL_optnumber(L, 2, 1.0)));
            return 1;
        }

        int math_tointeger(lua_State* L)
        {
            int numeric = 0;
            const double value = lua_tonumberx(L, 1, &numeric);
            if (numeric && value >= -0x1p63 && value < 0x1p63 && std::trunc(value) == value)
                lua_pushnumber(L, value);
            else
                lua_pushnil(L);
            return 1;
        }

        // Luau has no io library. Keep the file operations used by trusted
        // project scripts, with a destructor for early returns and errors.
        constexpr const char* file_type = "spartan.file";

        int file_error(lua_State* L)
        {
            const std::error_code error(errno, std::generic_category());
            lua_pushnil(L);
            lua_pushstring(L, error.message().c_str());
            lua_pushinteger(L, error.value());
            return 3;
        }

        int file_open(lua_State* L)
        {
            const char* path = luaL_checkstring(L, 1);
            const char* mode = luaL_optstring(L, 2, "r");
            const std::string_view options(mode);
            if (options.empty() || options.find_first_of("rwa") != 0 ||
                (options.size() > 1 && options.substr(1) != "b"))
                luaL_argerror(L, 2, "expected r, w or a, optionally followed by b");

            auto file = static_cast<FILE**>(lua_newuserdatadtor(L, sizeof(FILE*), [](lua_State*, void* data)
            {
                if (FILE* handle = *static_cast<FILE**>(data))
                    std::fclose(handle);
            }));
            *file = nullptr;
            if (fopen_s(file, path, mode) != 0)
                return file_error(L);
            luaL_getmetatable(L, file_type);
            lua_setmetatable(L, -2);
            return 1;
        }

        FILE*& checked_file(lua_State* L, int index = 1)
        {
            FILE*& file = *static_cast<FILE**>(luaL_checkudata(L, index, file_type));
            if (!file)
                luaL_error(L, "attempt to use a closed file");
            return file;
        }

        int file_close(lua_State* L)
        {
            if (std::fclose(std::exchange(checked_file(L), nullptr)) != 0)
                return file_error(L);
            lua_pushboolean(L, true);
            return 1;
        }

        int file_write(lua_State* L)
        {
            FILE* file = checked_file(L);
            for (int i = 2; i <= lua_gettop(L); ++i)
            {
                size_t size = 0;
                const char* text = luaL_checklstring(L, i, &size);
                if (std::fwrite(text, 1, size, file) != size)
                    return file_error(L);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int read_line(lua_State* L, FILE* file)
        {
            std::string line;
            int ch;
            while ((ch = std::fgetc(file)) != EOF && ch != '\n')
                line += static_cast<char>(ch);
            if (std::ferror(file))
                return file_error(L);
            if (ch == EOF && line.empty())
                lua_pushnil(L);
            else
                lua_pushlstring(L, line.data(), line.size());
            return 1;
        }

        int file_read(lua_State* L)
        {
            FILE* file = checked_file(L);
            const std::string_view format = luaL_optstring(L, 2, "*l");
            if (format == "*l" || format == "l")
                return read_line(L, file);
            if (format != "*a" && format != "a")
                luaL_argerror(L, 2, "expected *l or *a");

            std::string contents;
            char buffer[4096];
            while (const size_t count = std::fread(buffer, 1, sizeof(buffer), file))
                contents.append(buffer, count);
            if (std::ferror(file))
                return file_error(L);
            lua_pushlstring(L, contents.data(), contents.size());
            return 1;
        }

        int file_lines(lua_State* L)
        {
            checked_file(L);
            lua_pushvalue(L, 1);
            lua_pushcclosure(L, [](lua_State* state)
            {
                return read_line(state, checked_file(state, lua_upvalueindex(1)));
            }, "file.lines", 1);
            return 1;
        }
    }

    void register_libraries(lua_State* L)
    {
        lua_pushcfunction(L, do_file, "dofile");
        lua_setglobal(L, "dofile");
        const luaL_Reg math_functions[] = { { "atan", math_atan }, { "tointeger", math_tointeger }, { nullptr, nullptr } };
        luaL_register(L, "math", math_functions);
        lua_pop(L, 1);

        const luaL_Reg methods[] = {
            { "read", file_read }, { "lines", file_lines }, { "write", file_write }, { "close", file_close }, { nullptr, nullptr }
        };
        luaL_newmetatable(L, file_type);
        luaL_register(L, nullptr, methods);
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__index");
        lua_pop(L, 1);

        const luaL_Reg io_functions[] = { { "open", file_open }, { nullptr, nullptr } };
        luaL_register(L, "io", io_functions);
        lua_pop(L, 1);
    }
}
