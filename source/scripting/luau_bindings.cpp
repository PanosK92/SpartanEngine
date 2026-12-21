/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "luau_bindings.h"

namespace spartan::scripting::luau
{
    namespace
    {
        int construct(lua_State* state)
        {
            // __call passes the class table before the constructor arguments.
            lua_pushvalue(state, lua_upvalueindex(1));
            lua_replace(state, 1);
            lua_call(state, lua_gettop(state) - 1, 1);
            return 1;
        }

        int equal(lua_State* state)
        {
            auto* a = static_cast<Object*>(lua_touserdatatagged(state, 1, object_tag));
            auto* b = static_cast<Object*>(lua_touserdatatagged(state, 2, object_tag));
            lua_pushboolean(state, a && b && a->key == b->key && a->pointer == b->pointer);
            return 1;
        }

        int get_field(lua_State* state)
        {
            if (lua_type(state, 2) == LUA_TNUMBER && lua_isfunction(state, lua_upvalueindex(3)))
            {
                lua_pushvalue(state, lua_upvalueindex(3));
                lua_insert(state, 1);
                lua_call(state, 2, 1);
                return 1;
            }

            lua_pushvalue(state, 2);
            if (lua_rawget(state, lua_upvalueindex(1)) == LUA_TFUNCTION)
            {
                lua_pushvalue(state, 1);
                lua_call(state, 1, 1);
                return 1;
            }

            lua_pushvalue(state, 2);
            lua_rawget(state, lua_upvalueindex(2));
            return 1;
        }

        int set_field(lua_State* state)
        {
            if (lua_type(state, 2) == LUA_TNUMBER && lua_isfunction(state, lua_upvalueindex(2)))
            {
                lua_pushvalue(state, lua_upvalueindex(2));
                lua_insert(state, 1);
                lua_call(state, 3, 0);
                return 0;
            }

            lua_pushvalue(state, 2);
            if (lua_rawget(state, lua_upvalueindex(1)) != LUA_TFUNCTION)
                luaL_error(state, "Unknown or read-only field");
            lua_pushvalue(state, 1);
            lua_pushvalue(state, 3);
            lua_call(state, 2, 0);
            return 0;
        }
    }

    UserType::UserType(lua_State* state, const char* name, void* key)
        : name(name), methods(create_named_table(state, name)), metatable(create_table(state))
    {
        metatable.push_to(state);
        lua_pushcfunction(state, equal, "__eq");
        lua_setfield(state, -2, "__eq");
        lua_rawsetp(state, LUA_REGISTRYINDEX, key);
        metatable.set("__type", name);
        metatable.set("__metatable", name);
    }

    void UserType::enable_constructor()
    {
        lua_State* state = methods.state();
        StackScope scope{state};
        methods.push_to(state);
        lua_newtable(state);
        lua_rawgetfield(state, -2, "new");
        lua_pushcclosure(state, construct, name, 1);
        lua_setfield(state, -2, "__call");
        lua_setmetatable(state, -2);
    }

    void UserType::finish()
    {
        // Most handles only expose methods. Luau can cache lookups on a table
        // directly, so only types with writable fields need dispatch functions.
        if (!getters.valid())
        {
            metatable.set("__index", methods);
            return;
        }

        lua_State* state = methods.state();
        StackScope scope{state};
        metatable.push_to(state);
        getters.push_to(state);
        methods.push_to(state);
        lua_rawgetfield(state, -3, "get_index");
        lua_pushcclosure(state, get_field, "__index", 3);
        lua_setfield(state, -2, "__index");
        setters.push_to(state);
        lua_rawgetfield(state, -2, "set_index");
        lua_pushcclosure(state, set_field, "__newindex", 2);
        lua_setfield(state, -2, "__newindex");
    }
}
