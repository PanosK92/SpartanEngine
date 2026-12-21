/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =======
#include <lua.h>
#include <lualib.h>
#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
//==================

namespace spartan::scripting
{
    void register_libraries(lua_State* state);
}

namespace spartan::scripting::luau
{
    int load_file(lua_State* state, const std::string& path);

    struct StackScope
    {
        lua_State* state;
        int top = lua_gettop(state);
        ~StackScope() { lua_settop(state, top); }
    };

    // References live in the registry shared by the main thread and its coroutines.
    class Value
    {
    public:
        Value() = default;
        Value(lua_State* state, int index);
        Value(const Value& other);
        Value(Value&& other) noexcept;
        Value& operator=(Value other) noexcept;
        ~Value();

        bool valid() const { return m_ref > LUA_REFNIL; }
        lua_State* state() const { return m_state; }
        void push_to(lua_State* state) const;
        template<typename T> bool is() const;
        template<typename T> T as() const;

    private:
        lua_State* m_state = nullptr;
        int m_ref = LUA_NOREF;
    };

    struct Result
    {
        Value value;
        std::string error;
        bool valid() const { return error.empty(); }
    };

    Result run_file(lua_State* state, const std::string& path);
    Result run_source(lua_State* state, const std::string& source);
    Result call(lua_State* state, int arguments);

    class Function : public Value
    {
    public:
        using Value::Value;
        template<typename... A> Result operator()(const A&... args) const;
    };

    class Table : public Value
    {
    public:
        using Value::Value;
        size_t size() const;
        bool read_only() const;
        template<typename T, typename K> T get(const K& key) const;
        template<typename K, typename V> void set(const K& key, const V& value) const;
        template<typename F> void for_each(F visit) const;

        template<typename K, typename T>
        T get_or(const K& key, T fallback) const
        {
            return get<std::optional<T>>(key).value_or(std::move(fallback));
        }

    private:
        static void lookup(lua_State* state);
    };

    Table globals(lua_State* state);
    Table create_table(lua_State* state, int array_size = 0, int fields = 0);
    Table create_named_table(lua_State* state, const char* name);

    template<typename T, template<typename...> class Template>
    constexpr bool instance_of = false;

    template<template<typename...> class Template, typename... Args>
    constexpr bool instance_of<Template<Args...>, Template> = true;

    template<typename T>
    constexpr bool is_sequence = instance_of<T, std::vector>;

    template<typename T, size_t Size>
    constexpr bool is_sequence<std::array<T, Size>> = true;

    // A private tag distinguishes engine handles from files, closures and newproxy().
    // The registry key identifies the C++ type even when two types have identical layouts.
    inline constexpr int object_tag = 1;
    template<typename T> inline char type_key;

    struct Object
    {
        void* key;
        void* pointer;
        void (*destroy)(Object*) = nullptr;
        bool shared = false;
    };

    template<typename T>
    struct Storage : Object
    {
        T value;
    };

    void register_objects(lua_State* state);
    void set_metatable(lua_State* state, void* key);

    template<typename T>
    Object* find_object(lua_State* state, int index)
    {
        auto* object = static_cast<Object*>(lua_touserdatatagged(state, index, object_tag));
        return object && object->key == &type_key<std::remove_cv_t<T>> ? object : nullptr;
    }

    template<typename T>
    void push_owned(lua_State* state, const T& value)
    {
        using Box = Storage<T>;
        static_assert(alignof(Box) <= 8);
        auto* box = new (lua_newuserdatatagged(state, sizeof(Box), object_tag)) Box{{}, value};
        if constexpr (!std::is_trivially_destructible_v<Box>)
            box->destroy = [](Object* object) { static_cast<Box*>(object)->~Box(); };

        if constexpr (instance_of<T, std::shared_ptr>)
        {
            box->key = &type_key<typename T::element_type>;
            box->pointer = value.get();
            box->shared = true;
        }
        else
        {
            box->key = &type_key<T>;
            box->pointer = &box->value;
        }
        set_metatable(state, box->key);
    }

    template<typename T>
    void push(lua_State* state, const T& value)
    {
        using U = std::decay_t<T>;
        if constexpr (std::is_base_of_v<Value, U>)
            value.push_to(state);
        else if constexpr (std::is_same_v<U, bool>)
            lua_pushboolean(state, value);
        else if constexpr (std::is_arithmetic_v<U> || std::is_enum_v<U>)
            lua_pushnumber(state, static_cast<double>(value));
        else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>)
            lua_pushlstring(state, value.data(), value.size());
        else if constexpr (std::is_same_v<U, const char*> || std::is_same_v<U, char*>)
            lua_pushstring(state, value);
        else if constexpr (instance_of<U, std::optional>)
        {
            if (value) push(state, *value);
            else lua_pushnil(state);
        }
        else if constexpr (std::is_pointer_v<U>)
        {
            if (!value)
            {
                lua_pushnil(state);
                return;
            }
            using Pointee = std::remove_cv_t<std::remove_pointer_t<U>>;
            void* key = &type_key<Pointee>;
            new (lua_newuserdatatagged(state, sizeof(Object), object_tag)) Object{key, const_cast<Pointee*>(value)};
            set_metatable(state, key);
        }
        else if constexpr (instance_of<U, std::shared_ptr>)
        {
            if (value) push_owned(state, value);
            else lua_pushnil(state);
        }
        else if constexpr (is_sequence<U>)
        {
            lua_createtable(state, static_cast<int>(value.size()), 0);
            int i = 0;
            for (const auto& item : value)
            {
                push(state, item);
                lua_rawseti(state, -2, ++i);
            }
        }
        else
            push_owned(state, value);
    }

    template<typename T>
    Value make_value(lua_State* state, const T& value)
    {
        StackScope scope{state};
        push(state, value);
        return Value(state, -1);
    }

    template<typename T>
    bool matches(lua_State* state, int index)
    {
        using U = std::remove_cvref_t<T>;
        if constexpr (std::is_same_v<U, lua_State*> || std::is_same_v<U, Value>)
            return true;
        else if constexpr (std::is_same_v<U, Function>)
            return lua_isfunction(state, index);
        else if constexpr (std::is_same_v<U, Table>)
            return lua_istable(state, index);
        else if constexpr (std::is_same_v<U, bool>)
            return lua_isboolean(state, index);
        else if constexpr (std::is_integral_v<U> || std::is_enum_v<U>)
        {
            if (lua_type(state, index) != LUA_TNUMBER) return false;
            const double n = lua_tonumber(state, index);
            using Number = typename std::conditional_t<std::is_enum_v<U>, std::underlying_type<U>, std::type_identity<U>>::type;
            return n >= static_cast<double>(std::numeric_limits<Number>::lowest()) && n < static_cast<double>(std::numeric_limits<Number>::max()) + 1.0;
        }
        else if constexpr (std::is_floating_point_v<U>)
            return lua_type(state, index) == LUA_TNUMBER;
        else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view> || std::is_same_v<U, const char*>)
            return lua_type(state, index) == LUA_TSTRING;
        else if constexpr (instance_of<U, std::optional>)
            return lua_isnoneornil(state, index) || matches<typename U::value_type>(state, index);
        else if constexpr (instance_of<U, std::shared_ptr>)
        {
            Object* object = find_object<typename U::element_type>(state, index);
            return object && object->shared;
        }
        else if constexpr (std::is_pointer_v<U>)
            return lua_isnil(state, index) || find_object<std::remove_pointer_t<U>>(state, index);
        else
            return find_object<U>(state, index) != nullptr;
    }

    // The caller checks the signature before unpacking it. Reference parameters bind
    // directly to userdata so mutations (Normalize, component setters) reach the owner.
    template<typename T>
    decltype(auto) read(lua_State* state, int index)
    {
        using U = std::remove_cvref_t<T>;
        if constexpr (std::is_same_v<U, lua_State*>)
            return state;
        else if constexpr (std::is_base_of_v<Value, U>)
            return U(state, index);
        else if constexpr (std::is_same_v<U, bool>)
            return lua_toboolean(state, index) != 0;
        else if constexpr (std::is_arithmetic_v<U> || std::is_enum_v<U>)
            return static_cast<U>(lua_tonumber(state, index));
        else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>)
        {
            size_t length = 0;
            const char* data = lua_tolstring(state, index, &length);
            return U(data, length);
        }
        else if constexpr (std::is_same_v<U, const char*>)
            return lua_tostring(state, index);
        else if constexpr (instance_of<U, std::optional>)
        {
            if (lua_isnoneornil(state, index)) return U{};
            return U{read<typename U::value_type>(state, index)};
        }
        else if constexpr (instance_of<U, std::shared_ptr>)
            return static_cast<Storage<U>*>(find_object<typename U::element_type>(state, index))->value;
        else if constexpr (std::is_pointer_v<U>)
        {
            Object* object = find_object<std::remove_pointer_t<U>>(state, index);
            return object ? static_cast<U>(object->pointer) : nullptr;
        }
        else
            return *static_cast<U*>(find_object<U>(state, index)->pointer);
    }

    template<typename T>
    bool Value::is() const
    {
        if (!valid()) return false;
        StackScope scope{state()};
        push_to(state());
        return matches<T>(state(), -1);
    }

    template<typename T>
    T Value::as() const
    {
        if (!valid()) return {};
        StackScope scope{state()};
        push_to(state());
        return matches<T>(state(), -1) ? read<T>(state(), -1) : T{};
    }

    template<typename T, typename K>
    T Table::get(const K& key) const
    {
        StackScope scope{state()};
        push_to(state());
        push(state(), key);
        lookup(state());
        return matches<T>(state(), -1) ? read<T>(state(), -1) : T{};
    }

    template<typename K, typename V>
    void Table::set(const K& key, const V& value) const
    {
        StackScope scope{state()};
        push_to(state());
        if (lua_getreadonly(state(), -1)) return;
        push(state(), key);
        push(state(), value);
        lua_rawset(state(), -3);
    }

    template<typename F>
    void Table::for_each(F visit) const
    {
        StackScope scope{state()};
        push_to(state());
        lua_pushnil(state());
        while (lua_next(state(), -2))
        {
            visit(Value(state(), -2), Value(state(), -1));
            lua_pop(state(), 1);
        }
    }

    template<typename... A>
    Result Function::operator()(const A&... args) const
    {
        if (!valid()) return {{}, "Missing function"};
        StackScope scope{state()};
        push_to(state());
        (push(state(), args), ...);
        return call(state(), sizeof...(A));
    }

    template<typename... A>
    Table create_table_with(lua_State* state, const A&... args)
    {
        Table result = create_table(state, 0, sizeof...(A) / 2);
        auto entries = std::tie(args...);
        [&]<size_t... I>(std::index_sequence<I...>)
        {
            (result.set(std::get<I * 2>(entries), std::get<I * 2 + 1>(entries)), ...);
        }(std::make_index_sequence<sizeof...(A) / 2>{});
        return result;
    }
}
