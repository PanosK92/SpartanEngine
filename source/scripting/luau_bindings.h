/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "luau.h"
#include <functional>

// C++ calls and visual nodes share a signature. Only the binding layer handles
// stack positions, argument conversion and dispatching overloaded functions.
namespace spartan::scripting::luau
{
    template<typename... F>
    struct Overloads
    {
        std::tuple<F...> functions;
    };

    template<typename... F>
    auto overload(F... functions)
    {
        return Overloads<F...>{std::make_tuple(functions...)};
    }

    template<typename T>
    struct Signature
    {
        static constexpr bool known = false;
    };

    template<typename R, typename... A>
    struct Signature<R(A...)>
    {
        static constexpr bool known  = true;
        static constexpr bool member = false;
        using result = R;
        using arguments = std::tuple<A...>;
    };

    template<typename R, typename... A>
    struct Signature<R (*)(A...)> : Signature<R(A...)> {};

    template<typename R, typename... A>
    struct Signature<R (*)(A...) noexcept> : Signature<R(A...)> {};

    template<typename R, typename C, typename... A>
    struct Signature<R (C::*)(A...)> : Signature<R(A...)>
    {
        static constexpr bool member = true;
    };

    template<typename R, typename C, typename... A>
    struct Signature<R (C::*)(A...) const> : Signature<R (C::*)(A...)> {};

    template<typename R, typename C, typename... A>
    struct Signature<R (C::*)(A...) noexcept> : Signature<R (C::*)(A...)> {};

    template<typename R, typename C, typename... A>
    struct Signature<R (C::*)(A...) const noexcept> : Signature<R (C::*)(A...)> {};

    // The closure itself is stored in an upvalue, so its call operator is a free function to Luau.
    template<typename F> requires requires { &F::operator(); }
    struct Signature<F> : Signature<decltype(&F::operator())>
    {
        static constexpr bool member = false;
    };

    template<typename F>
    using callable_traits = Signature<std::decay_t<F>>;

    // a free callable whose first argument is the owner is a method, lua calls both with self first
    template <typename Owner, typename Tuple>
    constexpr bool first_argument_is_owner()
    {
        if constexpr (std::tuple_size_v<Tuple> == 0 || std::is_void_v<Owner>)
        {
            return false;
        }
        else
        {
            using First = std::remove_cv_t<std::remove_pointer_t<std::remove_cvref_t<std::tuple_element_t<0, Tuple>>>>;
            return std::is_same_v<First, Owner> || std::is_base_of_v<First, Owner>;
        }
    }

    template<typename T>
    int push_result(lua_State* state, const T& value)
    {
        if constexpr (instance_of<T, std::tuple> || instance_of<T, std::pair>)
        {
            std::apply([&](const auto&... item) { (push(state, item), ...); }, value);
            return std::tuple_size_v<T>;
        }
        else
        {
            push(state, value);
            return 1;
        }
    }

    // A member pointer can name a base class method. Unwrap the registered
    // owner first and let std::invoke perform the C++ base adjustment.
    template<typename Owner, typename F, size_t... I>
    int invoke(lua_State* state, const F& function, bool overloaded, std::index_sequence<I...>)
    {
        using Traits = callable_traits<F>;
        using Args   = typename Traits::arguments;
        // Only a leading lua_State* is injected. It occupies no script argument.
        constexpr int injected = (0 + ... + int(std::is_same_v<std::tuple_element_t<I, Args>, lua_State*>));
        if constexpr (injected)
            static_assert(injected == 1 && std::is_same_v<std::tuple_element_t<0, Args>, lua_State*>);

        constexpr int first = 1 + int(Traits::member) - injected;
        if (overloaded && lua_gettop(state) > int(sizeof...(I)) + first - 1)
            return -1;

        if constexpr (Traits::member || first_argument_is_owner<Owner, Args>())
        {
            if (!find_object<Owner>(state, 1)) return -1;
        }
        if (!(matches<std::tuple_element_t<I, Args>>(state, first + int(I)) && ...))
            return -1;

        auto run = [&]() -> decltype(auto)
        {
            if constexpr (Traits::member)
                return std::invoke(function, read<Owner&>(state, 1), read<std::tuple_element_t<I, Args>>(state, first + int(I))...);
            else
                return std::invoke(function, read<std::tuple_element_t<I, Args>>(state, first + int(I))...);
        };
        if constexpr (std::is_void_v<typename Traits::result>)
        {
            run();
            return 0;
        }
        else
            return push_result(state, run());
    }

    template<typename Owner, bool Overloaded, typename F>
    bool try_invoke(lua_State* state, const F& function, int& count)
    {
        using Args = typename callable_traits<F>::arguments;
        count = invoke<Owner>(state, function, Overloaded, std::make_index_sequence<std::tuple_size_v<Args>>{});
        return count >= 0;
    }

    template<typename Owner, typename... F>
    void bind_function(const Table& table, const char* key, const Overloads<F...>& group)
    {
        using Group = Overloads<F...>;
        lua_State* state = table.state();
        StackScope scope{state};
        table.push_to(state);
        new (lua_newuserdatadtor(state, sizeof(Group), [](lua_State*, void* data) { static_cast<Group*>(data)->~Group(); })) Group(group);
        const lua_CFunction dispatch = [](lua_State* state)
        {
            const auto* group = static_cast<Group*>(lua_touserdata(state, lua_upvalueindex(1)));
            int count = -1;
            const bool matched = std::apply([&](const auto&... fn)
            {
                return (try_invoke<Owner, (sizeof...(F) > 1)>(state, fn, count) || ...);
            }, group->functions);
            if (!matched)
                luaL_error(state, "Invalid arguments to %s (%d supplied)", lua_tostring(state, lua_upvalueindex(2)), lua_gettop(state));
            return count;
        };
        lua_pushstring(state, key);
        lua_pushcclosure(state, dispatch, key, 2);
        lua_rawsetfield(state, -2, key);
    }

    struct UserType
    {
        const char* name;
        Table methods;
        Table metatable;
        Table getters;
        Table setters;

        UserType(lua_State* state, const char* name, void* key);
        void finish();
        void enable_constructor();
    };
}
