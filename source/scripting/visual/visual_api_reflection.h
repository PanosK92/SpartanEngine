/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "visual_api.h"
#include "../luau_bindings.h"

// Each C++ signature drives both the Luau call and the corresponding visual node.
namespace spartan::scripting::visual
{
    using luau::overload;
    using luau::Overloads;

    template<typename... Signatures>
    struct Constructors {};

    struct Metamethod
    {
        const char* key;
        const char* symbol;
    };

    namespace meta
    {
        constexpr Metamethod addition       = {"__add", "+"};
        constexpr Metamethod subtraction    = {"__sub", "-"};
        constexpr Metamethod multiplication = {"__mul", "*"};
        constexpr Metamethod division       = {"__div", "/"};
        constexpr Metamethod equal_to       = {"__eq", "=="};
        constexpr Metamethod unary_minus    = {"__unm", "unm"};
        constexpr Metamethod to_string      = {"__tostring", nullptr};
        constexpr Metamethod length         = {"__len", nullptr};
        constexpr Metamethod index          = {"get_index", nullptr};
        constexpr Metamethod new_index      = {"set_index", nullptr};
    }

    namespace reflection
    {
        using luau::bind_function;
        using luau::callable_traits;
        using luau::first_argument_is_owner;
        using luau::instance_of;
        using luau::UserType;

        template<typename T>
        constexpr bool is_string_like = std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || std::is_same_v<T, const char*> || std::is_same_v<T, char*> ||
                                        (std::is_array_v<T> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<T>>, char>);

        template<typename T>
        constexpr bool is_lua_table = std::is_same_v<T, luau::Table> || luau::is_sequence<T>;

        template<typename T>
        detail::TypeCapture capture_type()
        {
            using U = std::remove_cvref_t<T>;
            detail::TypeCapture capture;

            if constexpr (std::is_same_v<U, bool>)
            {
                capture.primitive = "boolean";
            }
            else if constexpr (std::is_enum_v<U>)
            {
                capture.cpp     = typeid(U);
                capture.is_enum = true;
            }
            else if constexpr (std::is_integral_v<U>)
            {
                capture.primitive = "integer";
            }
            else if constexpr (std::is_floating_point_v<U>)
            {
                capture.primitive = "number";
            }
            else if constexpr (is_string_like<U>)
            {
                capture.primitive = "string";
            }
            else if constexpr (std::is_pointer_v<U>)
            {
                capture          = capture_type<std::remove_pointer_t<U>>();
                capture.nullable = true;
            }
            else if constexpr (instance_of<U, std::shared_ptr> || instance_of<U, std::unique_ptr>)
            {
                capture          = capture_type<typename U::element_type>();
                capture.nullable = true;
            }
            else if constexpr (is_lua_table<U>)
            {
                capture.primitive = "table";
            }
            else if constexpr (std::is_same_v<U, luau::Function>)
            {
                capture.primitive = "function";
            }
            else if constexpr (std::is_same_v<U, luau::Value> || std::is_void_v<U>)
            {
                capture.primitive = "any";
            }
            else if constexpr (std::is_class_v<U>)
            {
                capture.cpp = typeid(U);
            }
            else
            {
                capture.primitive = "any";
            }

            return capture;
        }

        template<typename T>
        void capture_parameter(std::vector<detail::ParameterCapture>& parameters, bool output)
        {
            using U = std::remove_cvref_t<T>;
            if constexpr (!std::is_same_v<U, lua_State*>)
            {
                auto& parameter = parameters.emplace_back();
                if constexpr (instance_of<U, std::optional>)
                {
                    parameter.type = capture_type<typename U::value_type>();
                    parameter.optional = !output;
                    parameter.type.nullable |= output;
                }
                else
                    parameter.type = capture_type<U>();
            }
        }

        template<typename Tuple, size_t Offset = 0>
        void capture_parameters(std::vector<detail::ParameterCapture>& parameters, bool output)
        {
            constexpr size_t count = std::tuple_size_v<Tuple> - Offset;
            parameters.reserve(count);
            [&]<size_t... I>(std::index_sequence<I...>)
            {
                (capture_parameter<std::tuple_element_t<I + Offset, Tuple>>(parameters, output), ...);
            }(std::make_index_sequence<count>{});
        }

        // Operators keep both operands. Only methods omit the implicit receiver.
        template<typename Owner, typename F, ApiKind Kind = ApiKind::Function>
        void record_callable(const char* owner, const char* name)
        {
            using Traits = callable_traits<F>;
            using Args   = typename Traits::arguments;
            using Return = std::remove_cvref_t<typename Traits::result>;
            constexpr bool explicit_self = Kind == ApiKind::Function && !Traits::member && first_argument_is_owner<Owner, Args>();

            detail::FunctionCapture function;
            function.owner = owner;
            function.name  = name;
            function.kind  = Traits::member || explicit_self ? ApiKind::Method : Kind;
            if constexpr (Kind == ApiKind::Operator)
                function.op = name;

            capture_parameters<Args, explicit_self ? 1 : 0>(function.parameters, false);
            if constexpr (instance_of<Return, std::tuple> || instance_of<Return, std::pair>)
                capture_parameters<Return>(function.returns, true);
            else if constexpr (!std::is_void_v<Return>)
                capture_parameter<Return>(function.returns, true);

            detail::add_function(std::move(function));
        }

        template<typename Owner, typename V>
        void bind_named(const char* owner, const luau::Table& table, const char* key, const V& value)
        {
            if constexpr (instance_of<V, Overloads>)
            {
                std::apply([&](const auto&... fn) { (record_callable<Owner, decltype(fn)>(owner, key), ...); }, value.functions);
                bind_function<Owner>(table, key, value);
            }
            else if constexpr (callable_traits<V>::known)
            {
                record_callable<Owner, V>(owner, key);
                bind_function<Owner>(table, key, overload(value));
            }
            else
            {
                detail::add_constant_raw(owner, key, capture_type<V>());
                table.set(key, value);
            }
        }

        template<typename Owner, typename... A>
        auto constructor(Owner (*)(A...))
        {
            return [](A... args) { return Owner(args...); };
        }

        template<typename Owner, typename... Signatures>
        void bind_entry(UserType& type, const char* key, Constructors<Signatures...>)
        {
            (record_callable<Owner, Signatures, ApiKind::Constructor>(type.name, type.name), ...);
            bind_function<void>(type.methods, key, overload(constructor(static_cast<Signatures*>(nullptr))...));
            type.enable_constructor();
        }

        template<typename Owner, typename... F>
        void bind_entry(UserType& type, Metamethod meta, const Overloads<F...>& group)
        {
            if (meta.symbol)
                (record_callable<Owner, F, ApiKind::Operator>(type.name, meta.symbol), ...);
            bind_function<Owner>(type.metatable, meta.key, group);
        }

        template<typename Owner, typename F>
        void bind_entry(UserType& type, Metamethod meta, const F& fn)
        {
            bind_entry<Owner>(type, meta, overload(fn));
        }

        template<typename Owner, typename V>
        void bind_entry(UserType& type, const char* key, const V& value)
        {
            if constexpr (std::is_member_object_pointer_v<V>)
            {
                using Field = std::remove_cvref_t<decltype(std::declval<Owner&>().*value)>;
                detail::add_property_raw(type.name, key, capture_type<Field>());
                if (!type.getters.valid())
                {
                    type.getters = luau::create_table(type.methods.state());
                    type.setters = luau::create_table(type.methods.state());
                }
                bind_function<Owner>(type.getters, key, overload([value](Owner& self) { return self.*value; }));
                bind_function<Owner>(type.setters, key, overload([value](Owner& self, Field field) { self.*value = field; }));
            }
            else
                bind_named<Owner>(type.name, type.methods, key, value);
        }
    }

    template<typename T, typename Base = void, typename... Args>
    void usertype(lua_State* state, const char* name, const Args&... args)
    {
        static_assert(sizeof...(Args) % 2 == 0);
        detail::add_owner(name, true, typeid(T));
        if constexpr (!std::is_void_v<Base>)
            detail::add_base(name, typeid(Base));

        reflection::UserType type(state, name, &luau::type_key<T>);
        auto entries = std::tie(args...);
        [&]<size_t... I>(std::index_sequence<I...>)
        {
            (reflection::bind_entry<T>(type, std::get<2 * I>(entries), std::get<2 * I + 1>(entries)), ...);
        }(std::make_index_sequence<sizeof...(Args) / 2>{});
        type.finish();
    }

    template<typename E>
    void enumeration(lua_State* state, const char* name, std::initializer_list<std::pair<const char*, E>> entries)
    {
        std::vector<std::pair<std::string, int64_t>> values;
        values.reserve(entries.size());
        for (const auto& [key, value] : entries)
            values.emplace_back(key, static_cast<int64_t>(value));
        detail::add_enum(state, name, typeid(E), std::move(values));
    }

    template<typename Owner>
    class NamedTable
    {
    public:
        NamedTable(lua_State* state, const char* name) : m_name(name)
        {
            if constexpr (std::is_void_v<Owner>)
            {
                m_table = luau::create_named_table(state, name);
                detail::add_owner(name, false, typeid(void));
            }
            else
                m_table = luau::globals(state).get<luau::Table>(name);
        }

        struct Entry
        {
            NamedTable& owner;
            const char* key;

            template<typename V>
            void operator=(const V& value)
            {
                reflection::bind_named<Owner>(owner.m_name, owner.m_table, key, value);
            }
        };

        Entry operator[](const char* key) { return {*this, key}; }

    private:
        const char* m_name;
        luau::Table m_table;
    };

    using table = NamedTable<void>;
    template<typename T> using usertype_extension = NamedTable<T>;
}
