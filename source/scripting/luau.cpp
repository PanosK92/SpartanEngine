/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "luau.h"
#include "visual/visual_graph.h"
#include <Luau/Compiler.h>

namespace spartan::scripting::luau
{
    namespace
    {
        Result failure(lua_State* state)
        {
            const char* message = lua_tostring(state, -1);
            return {{}, message && *message ? message : "Luau error"};
        }
    }

    Value::Value(lua_State* state, int index) : m_state(lua_mainthread(state)), m_ref(lua_ref(state, index))
    {
    }

    Value::Value(const Value& other) : m_state(other.m_state)
    {
        if (other.valid())
        {
            StackScope scope{m_state};
            other.push_to(m_state);
            m_ref = lua_ref(m_state, -1);
        }
    }

    Value::Value(Value&& other) noexcept : m_state(other.m_state), m_ref(std::exchange(other.m_ref, LUA_NOREF))
    {
    }

    Value& Value::operator=(Value other) noexcept
    {
        std::swap(m_state, other.m_state);
        std::swap(m_ref, other.m_ref);
        return *this;
    }

    Value::~Value()
    {
        if (valid()) lua_unref(m_state, m_ref);
    }

    void Value::push_to(lua_State* state) const
    {
        if (valid()) lua_getref(state, m_ref);
        else lua_pushnil(state);
    }

    bool Table::read_only() const
    {
        StackScope scope{state()};
        push_to(state());
        return lua_getreadonly(state(), -1) != 0;
    }

    void Table::lookup(lua_State* state)
    {
        // Plain script tables need no call frame. An inherited property can
        // execute arbitrary script code, even when read from the inspector.
        if (!lua_getmetatable(state, -2))
        {
            lua_rawget(state, -2);
            return;
        }
        lua_pop(state, 1);
        lua_pushcfunction(state, [](lua_State* state)
        {
            lua_gettable(state, 1);
            return 1;
        }, "get");
        lua_insert(state, -3);
        if (lua_pcall(state, 2, 1, 0) != LUA_OK)
        {
            SP_LOG_ERROR("Luau table lookup failed: %s", lua_tostring(state, -1));
            lua_pop(state, 1);
            lua_pushnil(state);
        }
    }

    size_t Table::size() const
    {
        StackScope scope{state()};
        push_to(state());
        return lua_objlen(state(), -1);
    }

    Table create_table(lua_State* state, int array_size, int fields)
    {
        StackScope scope{state};
        lua_createtable(state, array_size, fields);
        return Table(state, -1);
    }

    Table create_named_table(lua_State* state, const char* name)
    {
        Table result = create_table(state);
        result.push_to(state);
        lua_setglobal(state, name);
        return result;
    }

    Table globals(lua_State* state)
    {
        return Table(state, LUA_GLOBALSINDEX);
    }

    Result call(lua_State* state, int arguments)
    {
        if (lua_pcall(state, arguments, 1, 0) != LUA_OK) return failure(state);
        return {Value(state, -1), {}};
    }

    int load_source(lua_State* L, const std::string& code, const std::string& chunk_name)
    {
        // math.atan also accepts a second argument in Spartan. Keep Luau's
        // fastcall and constant folding from substituting the unary builtin.
        static const char* const disabled[] = { "math.atan", nullptr };
        Luau::CompileOptions options;
        options.disabledBuiltins = disabled;
        const std::string bytecode = Luau::compile(code, options);
        return luau_load(L, chunk_name.c_str(), bytecode.data(), bytecode.size(), 0);
    }

    int load_file(lua_State* L, const std::string& path)
    {
        std::string code;
        if (!FileSystem::ReadFile(path, code))
        {
            lua_pushfstring(L, "Could not read script '%s'", path.c_str());
            return 1;
        }
        if (code.starts_with("\xef\xbb\xbf"))
            code.erase(0, 3);

        visual::upgrade_legacy_source(code);
        return load_source(L, code, "@" + path);
    }

    Result run_file(lua_State* state, const std::string& path)
    {
        StackScope scope{state};
        if (load_file(state, path) != LUA_OK) return failure(state);
        return call(state, 0);
    }

    Result run_source(lua_State* state, const std::string& source)
    {
        StackScope scope{state};
        if (load_source(state, source, "=console") != LUA_OK) return failure(state);
        return call(state, 0);
    }

    void register_objects(lua_State* state)
    {
        lua_setuserdatadtor(state, object_tag, [](lua_State*, void* memory)
        {
            auto* object = static_cast<Object*>(memory);
            if (object->destroy) object->destroy(object);
        });
    }

    void set_metatable(lua_State* state, void* key)
    {
        lua_rawgetp(state, LUA_REGISTRYINDEX, key);
        lua_setmetatable(state, -2);
    }
}
