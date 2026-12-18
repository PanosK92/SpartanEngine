/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

// skip heavy /O2 codegen for one-time startup Lua registration in development builds
#if defined(DEVELOPMENT) && defined(_MSC_VER)
#pragma optimize("", off)
#endif

//= INCLUDES ===============
#include <sol/sol.hpp>
#include <array>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "visual_api.h"
//==========================

// drop in replacements for the sol2 registration calls, each records the c++ signature for the node graph and then
// registers exactly what sol2 would have
//
//   visual::usertype<Entity>(state, "Entity", "GetName", &Entity::GetObjectName, ...)   instead of state.new_usertype<Entity>(...)
//   visual::enumeration<KeyCode>(state, "KeyCode", {{"W", KeyCode::W}, ...})                          instead of state.new_enum(...)
//   visual::table table(state, "World"); table["GetName"] = &World::GetName;            instead of state.create_named_table(...)
//   visual::usertype_extension<Physics> type(state, "Physics"); type["X"] = ...;        instead of sol::usertype<Physics> type = state["Physics"]
namespace spartan::scripting::visual
{
    namespace reflection
    {
        // signatures
        template <typename F>
        struct function_traits
        {
            static constexpr bool known = false;
        };

        template <typename R, typename... A>
        struct function_traits<R (*)(A...)>
        {
            static constexpr bool known  = true;
            static constexpr bool member = false;
            using object                 = void;
            using result                 = R;
            using arguments              = std::tuple<A...>;
        };

        template <typename R, typename... A>
        struct function_traits<R (*)(A...) noexcept> : function_traits<R (*)(A...)>
        {
        };

        template <typename R, typename... A>
        struct function_traits<R(A...)> : function_traits<R (*)(A...)>
        {
        };

        template <typename R, typename C, typename... A>
        struct function_traits<R (C::*)(A...)>
        {
            static constexpr bool known  = true;
            static constexpr bool member = true;
            using object                 = C;
            using result                 = R;
            using arguments              = std::tuple<A...>;
        };

        template <typename R, typename C, typename... A>
        struct function_traits<R (C::*)(A...) const> : function_traits<R (C::*)(A...)>
        {
        };

        template <typename R, typename C, typename... A>
        struct function_traits<R (C::*)(A...) noexcept> : function_traits<R (C::*)(A...)>
        {
        };

        template <typename R, typename C, typename... A>
        struct function_traits<R (C::*)(A...) const noexcept> : function_traits<R (C::*)(A...)>
        {
        };

        // a lambda's call operator is a member of the closure, lua sees a free function
        template <typename F>
        struct call_operator_traits
        {
            static constexpr bool known = false;
        };

        template <typename R, typename L, typename... A>
        struct call_operator_traits<R (L::*)(A...)>
        {
            static constexpr bool known  = true;
            static constexpr bool member = false;
            using object                 = void;
            using result                 = R;
            using arguments              = std::tuple<A...>;
        };

        template <typename R, typename L, typename... A>
        struct call_operator_traits<R (L::*)(A...) const> : call_operator_traits<R (L::*)(A...)>
        {
        };

        template <typename R, typename L, typename... A>
        struct call_operator_traits<R (L::*)(A...) noexcept> : call_operator_traits<R (L::*)(A...)>
        {
        };

        template <typename R, typename L, typename... A>
        struct call_operator_traits<R (L::*)(A...) const noexcept> : call_operator_traits<R (L::*)(A...)>
        {
        };

        template <typename F, typename = void>
        struct callable_traits : function_traits<std::decay_t<F>>
        {
        };

        template <typename F>
        struct callable_traits<F, std::void_t<decltype(&std::decay_t<F>::operator())>> : call_operator_traits<decltype(&std::decay_t<F>::operator())>
        {
        };

        // type classification
        template <typename T, template <typename...> class Template>
        struct is_instance : std::false_type
        {
        };

        template <template <typename...> class Template, typename... A>
        struct is_instance<Template<A...>, Template> : std::true_type
        {
        };

        template <typename T>
        struct is_std_array : std::false_type
        {
        };

        template <typename T, size_t N>
        struct is_std_array<std::array<T, N>> : std::true_type
        {
        };

        template <typename T>
        constexpr bool is_string_like = std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || std::is_same_v<T, const char*> || std::is_same_v<T, char*> ||
                                        (std::is_array_v<T> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<T>>, char>);

        template <typename T>
        constexpr bool is_lua_table = std::is_same_v<T, sol::table> || std::is_same_v<T, sol::lua_table> || std::is_same_v<T, sol::global_table> || is_instance<T, std::vector>::value ||
                                      is_instance<T, std::map>::value || is_instance<T, std::unordered_map>::value || is_std_array<T>::value;

        template <typename T>
        constexpr bool is_lua_function = std::is_same_v<T, sol::function> || std::is_same_v<T, sol::protected_function> || std::is_same_v<T, sol::unsafe_function>;

        template <typename T>
        constexpr bool is_lua_any = std::is_same_v<T, sol::object> || std::is_same_v<T, sol::reference> || std::is_same_v<T, sol::lua_nil_t> || std::is_same_v<T, sol::userdata>;

        // arguments sol2 fills in itself, lua never passes them
        template <typename T>
        constexpr bool is_injected = std::is_same_v<T, sol::this_state> || std::is_same_v<T, sol::this_main_state> || std::is_same_v<T, sol::this_environment>;

        template <typename T>
        detail::TypeCapture capture_type()
        {
            using U = std::remove_cv_t<std::remove_reference_t<T>>;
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
            else if constexpr (is_instance<U, std::shared_ptr>::value || is_instance<U, std::unique_ptr>::value)
            {
                capture          = capture_type<typename U::element_type>();
                capture.nullable = true;
            }
            else if constexpr (is_lua_table<U>)
            {
                capture.primitive = "table";
            }
            else if constexpr (is_lua_function<U>)
            {
                capture.primitive = "function";
            }
            else if constexpr (is_lua_any<U> || std::is_void_v<U>)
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

        template <typename T>
        void capture_parameter(detail::ParameterCapture* out, size_t& count)
        {
            using U = std::remove_cv_t<std::remove_reference_t<T>>;
            if constexpr (is_injected<U>)
            {
                return;
            }
            else if constexpr (std::is_same_v<U, sol::variadic_args>)
            {
                detail::ParameterCapture& parameter = out[count++];
                parameter.type.primitive            = "any";
                parameter.variadic                  = true;
                parameter.optional                  = true;
            }
            else if constexpr (is_instance<U, sol::optional>::value || is_instance<U, std::optional>::value)
            {
                detail::ParameterCapture& parameter = out[count++];
                parameter.type                      = capture_type<typename U::value_type>();
                parameter.optional                  = true;
            }
            else
            {
                detail::ParameterCapture& parameter = out[count++];
                parameter.type                      = capture_type<U>();
            }
        }

        template <typename Tuple, size_t Offset, size_t... I>
        void capture_parameters_from(detail::ParameterCapture* out, size_t& count, std::index_sequence<I...>)
        {
            (capture_parameter<std::tuple_element_t<I + Offset, Tuple>>(out, count), ...);
        }

        template <typename Tuple>
        constexpr size_t return_capacity()
        {
            using U = std::remove_cv_t<std::remove_reference_t<Tuple>>;
            if constexpr (std::is_void_v<U>)
            {
                return 0;
            }
            else if constexpr (is_instance<U, std::tuple>::value || is_instance<U, std::pair>::value)
            {
                return std::tuple_size_v<U>;
            }
            else
            {
                return 1;
            }
        }

        template <typename R>
        void capture_returns(detail::ParameterCapture* out, size_t& count)
        {
            using U = std::remove_cv_t<std::remove_reference_t<R>>;
            if constexpr (std::is_void_v<U>)
            {
                return;
            }
            else if constexpr (is_instance<U, std::tuple>::value || is_instance<U, std::pair>::value)
            {
                capture_parameters_from<U, 0>(out, count, std::make_index_sequence<std::tuple_size_v<U>>{});
                for (size_t i = 0; i < count; i++)
                {
                    out[i].optional = false;
                }
            }
            else if constexpr (is_instance<U, sol::optional>::value || is_instance<U, std::optional>::value)
            {
                detail::ParameterCapture& value = out[count++];
                value.type                      = capture_type<typename U::value_type>();
                value.type.nullable             = true;
            }
            else
            {
                detail::ParameterCapture& value = out[count++];
                value.type                      = capture_type<U>();
            }
        }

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
                using First = std::remove_cv_t<std::remove_pointer_t<std::remove_cv_t<std::remove_reference_t<std::tuple_element_t<0, Tuple>>>>>;
                return std::is_same_v<First, Owner> || std::is_base_of_v<First, Owner>;
            }
        }

        // Owner is the usertype (void for tables and globals)
        template <typename Owner, typename F>
        void record_callable(const char* owner, const char* name, ApiKind static_kind = ApiKind::Function)
        {
            using traits = callable_traits<F>;

            if constexpr (!traits::known)
            {
                // generic lambdas and functors with overloaded call operators carry no single signature
                detail::add_unreflected_raw(owner, name, std::is_void_v<Owner> ? static_kind : ApiKind::Method);
            }
            else
            {
                using arguments = typename traits::arguments;
                constexpr size_t arg_cap = std::tuple_size_v<arguments> > 0 ? std::tuple_size_v<arguments> : 1;
                constexpr size_t ret_cap = return_capacity<typename traits::result>() > 0 ? return_capacity<typename traits::result>() : 1;

                detail::ParameterCapture params[arg_cap];
                detail::ParameterCapture rets[ret_cap];
                size_t param_count = 0;
                size_t ret_count   = 0;

                capture_returns<typename traits::result>(rets, ret_count);

                ApiKind kind = static_kind;
                if constexpr (traits::member)
                {
                    kind = ApiKind::Method;
                    capture_parameters_from<arguments, 0>(params, param_count, std::make_index_sequence<std::tuple_size_v<arguments>>{});
                }
                else if constexpr (first_argument_is_owner<Owner, arguments>())
                {
                    kind = ApiKind::Method;
                    capture_parameters_from<arguments, 1>(params, param_count, std::make_index_sequence<std::tuple_size_v<arguments> - 1>{});
                }
                else
                {
                    capture_parameters_from<arguments, 0>(params, param_count, std::make_index_sequence<std::tuple_size_v<arguments>>{});
                }

                detail::add_function_raw(owner, name, kind, nullptr, params, param_count, rets, ret_count, true);
            }
        }

        template <typename Owner, typename... A>
        void record_constructor_types(const char* owner, sol::types<A...>);

        // a constructor signature from sol::constructors, Vector3(float, float, float)
        template <typename Owner, typename Signature>
        void record_constructor(const char* owner)
        {
            if constexpr (std::is_function_v<Signature>)
            {
                using traits    = function_traits<Signature>;
                using arguments = typename traits::arguments;
                constexpr size_t arg_cap = std::tuple_size_v<arguments> > 0 ? std::tuple_size_v<arguments> : 1;
                detail::ParameterCapture params[arg_cap];
                detail::ParameterCapture rets[1];
                size_t param_count = 0;
                size_t ret_count   = 0;
                capture_parameters_from<arguments, 0>(params, param_count, std::make_index_sequence<std::tuple_size_v<arguments>>{});
                capture_returns<Owner>(rets, ret_count);
                detail::add_function_raw(owner, owner, ApiKind::Constructor, nullptr, params, param_count, rets, ret_count, true);
            }
            else if constexpr (is_instance<Signature, sol::types>::value)
            {
                record_constructor_types<Owner>(owner, Signature{});
            }
        }

        template <typename Owner, typename... A>
        void record_constructor_types(const char* owner, sol::types<A...>)
        {
            record_constructor<Owner, Owner(A...)>(owner);
        }

        template <typename Owner, typename... Signatures>
        void record_constructors(const char* owner, const sol::constructor_list<Signatures...>&)
        {
            (record_constructor<Owner, Signatures>(owner), ...);
        }

        inline const char* operator_symbol(sol::meta_function function)
        {
            switch (function)
            {
                case sol::meta_function::addition:              return "+";
                case sol::meta_function::subtraction:           return "-";
                case sol::meta_function::multiplication:        return "*";
                case sol::meta_function::division:              return "/";
                case sol::meta_function::modulus:               return "%";
                case sol::meta_function::power_of:              return "^";
                case sol::meta_function::concatenation:         return "..";
                case sol::meta_function::equal_to:              return "==";
                case sol::meta_function::less_than:             return "<";
                case sol::meta_function::less_than_or_equal_to: return "<=";
                case sol::meta_function::unary_minus:           return "unm";
                default:                                        return nullptr;
            }
        }

        template <typename Owner, typename F>
        void record_operator(const char* owner, const char* symbol)
        {
            using traits = callable_traits<F>;
            if constexpr (traits::known)
            {
                using arguments = typename traits::arguments;
                constexpr size_t arg_cap = std::tuple_size_v<arguments> > 0 ? std::tuple_size_v<arguments> : 1;
                constexpr size_t ret_cap = return_capacity<typename traits::result>() > 0 ? return_capacity<typename traits::result>() : 1;
                detail::ParameterCapture params[arg_cap];
                detail::ParameterCapture rets[ret_cap];
                size_t param_count = 0;
                size_t ret_count   = 0;
                capture_parameters_from<arguments, 0>(params, param_count, std::make_index_sequence<std::tuple_size_v<arguments>>{});
                capture_returns<typename traits::result>(rets, ret_count);
                detail::add_function_raw(owner, symbol, ApiKind::Operator, symbol, params, param_count, rets, ret_count, true);
            }
        }

        template <typename Owner, typename... F>
        void record_operator_overloads(const char* owner, const char* symbol, const sol::overload_set<F...>&)
        {
            (record_operator<Owner, F>(owner, symbol), ...);
        }

        template <typename Owner, typename V>
        void record_meta(const char* owner, sol::meta_function key, const V& value)
        {
            const char* symbol = operator_symbol(key);
            if (!symbol)
            {
                // index, new_index, to_string and length are how lua reads the type, not calls a graph makes
                return;
            }

            if constexpr (is_instance<V, sol::overload_set>::value)
            {
                record_operator_overloads<Owner>(owner, symbol, value);
            }
            else
            {
                record_operator<Owner, V>(owner, symbol);
            }
        }

        template <typename Owner, typename... F>
        void record_overloads(const char* owner, const char* name, const sol::overload_set<F...>&)
        {
            (record_callable<Owner, F>(owner, name), ...);
        }

        template <typename Owner, typename... F>
        void record_factories(const char* owner, const char* name, const sol::factory_wrapper<F...>&)
        {
            (record_callable<void, F>(owner, name, ApiKind::Function), ...);
        }

        // one name = value pair of a usertype or table
        template <typename Owner, typename V>
        void record_named(const char* owner, const char* name, const V& value)
        {
            using U = std::decay_t<V>;
            if constexpr (std::is_member_object_pointer_v<U>)
            {
                using Field = std::remove_cv_t<std::remove_reference_t<decltype(std::declval<Owner&>().*value)>>;
                detail::add_property_raw(owner, name, capture_type<Field>());
            }
            else if constexpr (is_instance<U, sol::var_wrapper>::value)
            {
                detail::add_constant_raw(owner, name, capture_type<decltype(value.value())>());
            }
            else if constexpr (is_instance<U, sol::overload_set>::value)
            {
                record_overloads<Owner>(owner, name, value);
            }
            else if constexpr (is_instance<U, sol::factory_wrapper>::value)
            {
                record_factories<Owner>(owner, name, value);
            }
            else if constexpr (is_instance<U, sol::constructor_list>::value)
            {
                record_constructors<Owner>(owner, value);
            }
            else if constexpr (std::is_enum_v<U> || std::is_arithmetic_v<U> || is_string_like<U>)
            {
                detail::add_constant_raw(owner, name, capture_type<U>());
            }
            else
            {
                record_callable<Owner, U>(owner, name);
            }
        }

        template <typename... B>
        void record_bases(const char* owner, const sol::bases<B...>&)
        {
            (detail::add_base(owner, typeid(B)), ...);
        }

        template <typename T>
        void record_bases(const char*, const T&)
        {
        }

        inline const char* to_c_str(const char* s)            { return s; }
        inline const char* to_c_str(const std::string& s)     { return s.c_str(); }
        inline const char* to_c_str(std::string_view s)       { return s.data(); }

        template <typename Owner, typename K, typename V>
        void record_entry(const char* owner, const K& key, const V& value)
        {
            using KU = std::decay_t<K>;
            using VU = std::decay_t<V>;
            if constexpr (std::is_same_v<KU, sol::meta_function>)
            {
                record_meta<Owner>(owner, key, value);
            }
            else if constexpr (std::is_same_v<KU, sol::call_construction>)
            {
                if constexpr (is_instance<VU, sol::constructor_list>::value)
                {
                    record_constructors<Owner>(owner, value);
                }
                else if constexpr (is_instance<VU, sol::factory_wrapper>::value)
                {
                    record_factories<Owner>(owner, owner, value);
                }
            }
            else if constexpr (std::is_same_v<KU, sol::base_classes_tag>)
            {
                record_bases(owner, value);
            }
            else if constexpr (is_string_like<KU> || std::is_same_v<KU, const char*>)
            {
                record_named<Owner>(owner, to_c_str(key), value);
            }
        }

        template <typename K>
        constexpr decltype(auto) decay_key(K&& key)
        {
            if constexpr (std::is_array_v<std::remove_reference_t<K>> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<K>>>, char>)
            {
                return static_cast<const char*>(key);
            }
            else
            {
                return std::forward<K>(key);
            }
        }

        template <typename Owner, typename K, typename V>
        void bind_one_entry(const char* owner, sol::usertype<Owner>& ut, K&& key, V&& value)
        {
            record_entry<Owner>(owner, key, value);
            ut.set(std::forward<K>(key), std::forward<V>(value));
        }

        template <typename Owner>
        void bind_entries(const char*, sol::usertype<Owner>&)
        {
        }

        template <typename Owner, typename K, typename V, typename... Rest>
            requires (sizeof...(Rest) < 14)
        void bind_entries(const char* owner, sol::usertype<Owner>& ut, K&& key, V&& value, Rest&&... rest)
        {
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K>(key)), std::forward<V>(value));
            if constexpr (sizeof...(Rest) > 0)
            {
                bind_entries<Owner>(owner, ut, std::forward<Rest>(rest)...);
            }
        }

        template <
            typename Owner,
            typename K0, typename V0, typename K1, typename V1, typename K2, typename V2, typename K3, typename V3,
            typename K4, typename V4, typename K5, typename V5, typename K6, typename V6, typename K7, typename V7,
            typename... Rest>
        void bind_entries(
            const char* owner, sol::usertype<Owner>& ut,
            K0&& k0, V0&& v0, K1&& k1, V1&& v1, K2&& k2, V2&& v2, K3&& k3, V3&& v3,
            K4&& k4, V4&& v4, K5&& k5, V5&& v5, K6&& k6, V6&& v6, K7&& k7, V7&& v7,
            Rest&&... rest)
        {
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K0>(k0)), std::forward<V0>(v0));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K1>(k1)), std::forward<V1>(v1));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K2>(k2)), std::forward<V2>(v2));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K3>(k3)), std::forward<V3>(v3));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K4>(k4)), std::forward<V4>(v4));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K5>(k5)), std::forward<V5>(v5));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K6>(k6)), std::forward<V6>(v6));
            bind_one_entry<Owner>(owner, ut, decay_key(std::forward<K7>(k7)), std::forward<V7>(v7));
            if constexpr (sizeof...(Rest) > 0)
            {
                bind_entries<Owner>(owner, ut, std::forward<Rest>(rest)...);
            }
        }
    }

    template <typename T, typename... Args>
    sol::usertype<T> usertype(sol::state_view state, const char* name, Args&&... args)
    {
        static_assert(sizeof...(Args) % 2 == 0, "usertype entries come in name, value pairs");
        constexpr bool has_no_construction = (std::is_same_v<sol::no_construction, sol::meta::unqualified_t<Args>> || ...);
        constexpr sol::automagic_flags enrollment_flags = has_no_construction
            ? sol::clear_flags(sol::automagic_flags::all, sol::automagic_flags::default_constructor)
            : sol::automagic_flags::all;
        sol::constant_automagic_enrollments<enrollment_flags> enrollments;
        enrollments.default_constructor = !(sol::detail::is_constructor_v<sol::meta::unqualified_t<Args>> || ...);
        enrollments.destructor          = !(sol::detail::is_destructor<sol::meta::unqualified_t<Args>>::value || ...);
        sol::usertype<T> ut             = state.new_usertype<T>(name, std::move(enrollments));
        detail::add_owner(name, true, typeid(T));
        reflection::bind_entries<T>(name, ut, std::forward<Args>(args)...);
        return ut;
    }

    template <typename E>
    void enumeration(sol::state_view state, const char* name, std::initializer_list<std::pair<const char*, E>> entries)
    {
        std::vector<std::pair<std::string, int64_t>> values;
        values.reserve(entries.size());
        for (const auto& [key, value] : entries)
        {
            values.emplace_back(key, static_cast<int64_t>(value));
        }
        detail::add_enum(state, name, typeid(E), std::move(values));
    }

    // a named lua table whose functions are recorded as they are assigned
    class table
    {
    public:
        table(sol::state_view state, const char* name) : m_name(name), m_table(state.create_named_table(name))
        {
            detail::add_owner(name, false, typeid(void));
        }

        class entry
        {
        public:
            entry(table& owner, const char* key) : m_owner(owner), m_key(key)
            {
            }

            template <typename V>
            entry& operator=(V&& value)
            {
                reflection::record_named<void>(m_owner.m_name, m_key, value);
                m_owner.m_table.set(m_key, std::forward<V>(value));
                return *this;
            }

        private:
            table& m_owner;
            const char* m_key;
        };

        entry operator[](const char* key)
        {
            return entry(*this, key);
        }

        sol::table& get()
        {
            return m_table;
        }

    private:
        const char* m_name;
        sol::table m_table;
    };

    // adds to a usertype that was registered elsewhere
    template <typename T>
    class usertype_extension
    {
    public:
        usertype_extension(sol::state_view state, const char* name) : m_name(name), m_type(make_type(state, name))
        {
        }

        class entry
        {
        public:
            entry(usertype_extension& owner, const char* key) : m_owner(owner), m_key(key)
            {
            }

            template <typename V>
            entry& operator=(V&& value)
            {
                reflection::record_named<T>(m_owner.m_name, m_key, value);
                m_owner.m_type.set(m_key, std::forward<V>(value));
                return *this;
            }

        private:
            usertype_extension& m_owner;
            const char* m_key;
        };

        entry operator[](const char* key)
        {
            return entry(*this, key);
        }

    private:
        static sol::usertype<T> make_type(sol::state_view state, const char* name)
        {
            sol::usertype<T> type = state[name];
            return type;
        }

        const char* m_name;
        sol::usertype<T> m_type;
    };

    // a global function, print and friends
    template <typename F>
    void global_function(sol::state_view state, const char* name, F&& function)
    {
        reflection::record_callable<void, std::decay_t<F>>("", name);
        state.set_function(name, std::forward<F>(function));
    }
}
