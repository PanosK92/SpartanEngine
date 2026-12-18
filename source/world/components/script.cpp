/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../../profiling/profiler.h"
#include "script.h"
SP_WARNINGS_OFF
#include <sol/sol.hpp>
SP_WARNINGS_ON
#include "../../../third_party/pugixml/pugixml.hpp"
#include "world/entity.h"
#include "world/world.h"
#include "light.h"
#include "../../scripting/scripting.h"

using namespace spartan;

struct Script::ScriptInstance
{
    sol::table table;
};

namespace
{
    void invoke_lifecycle(sol::table& script, const char* callback, Entity* entity, const std::string& path)
    {
        if (!script.valid()) return;
        sol::protected_function function = script[callback];
        if (!function.valid()) return; // optional lifecycle callback
        sol::protected_function_result result = function(script, entity);
        if (!result.valid())
        {
            sol::error error = result;
            SP_LOG_ERROR("Lua %s failed (%s, entity %llu): %s", callback, path.c_str(),
                static_cast<unsigned long long>(entity->GetObjectId()), error.what());
        }
    }

    bool is_simulation_active()
    {
        return Engine::IsPlayingUnpaused();
    }

    void save_lua_value(pugi::xml_node& node, const std::string& key_name, const sol::object& value)
    {
        if (key_name.empty() || key_name == "file_path")
        {
            return;
        }

        pugi::xml_attribute attr = node.attribute(key_name.c_str());
        if (!attr)
        {
            attr = node.append_attribute(key_name.c_str());
        }

        // sol reports every lua number as an int, so a fraction like 0.25 has to be written from the double
        if (value.get_type() == sol::type::number)
        {
            char text[32];
            snprintf(text, sizeof(text), "%.15g", value.as<double>());
            attr.set_value(text);
        }
        else if (value.is<bool>())
        {
            attr = value.as<bool>();
        }
        else if (value.is<std::string>())
        {
            const std::string string_value = value.as<std::string>();
            attr = string_value.c_str();
        }
    }

    void save_lua_table(pugi::xml_node& node, const sol::table& table)
    {
        for (auto& [key, value] : table)
        {
            if (!key.is<std::string>())
            {
                continue;
            }

            save_lua_value(node, key.as<std::string>(), value);
        }
    }

    // deferred inits outlive their component when a builder or a clear removes it first,
    // the serial guards against a new script reusing a freed address
    std::mutex live_scripts_mutex;
    std::unordered_map<const Script*, uint64_t> live_scripts;
    std::atomic<uint64_t> next_serial = 1;

    bool is_script_alive(const Script* script, uint64_t serial)
    {
        std::lock_guard lock(live_scripts_mutex);
        auto it = live_scripts.find(script);
        return it != live_scripts.end() && it->second == serial;
    }
}

Script::Script(Entity* Entity)
    :Component(Entity)
    ,m_instance(std::make_unique<ScriptInstance>())
{
    m_serial = next_serial.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(live_scripts_mutex);
        live_scripts[this] = m_serial;
    }

    RegisterAttribute("file_path", "std::string",
        [this]()
        {
            return file_path;
        },
        [this](const std::any& value)
        {
            LoadScriptFile(std::any_cast<std::string>(value));
        }, true);
}

Script::~Script()
{
    std::lock_guard lock(live_scripts_mutex);
    live_scripts.erase(this);
}

bool Script::IsScriptLoaded() const
{
    return m_instance && m_instance->table.valid();
}

sol::table& Script::GetScriptTable()
{
    return m_instance->table;
}

void Script::GetProperties(std::vector<Property>& out_properties, std::vector<std::string>& out_code_members) const
{
    out_properties.clear();
    out_code_members.clear();
    if (!IsScriptLoaded())
    {
        return;
    }

    const sol::table& script_table = m_instance->table;
    for (auto&& [K, V] : script_table)
    {
        if (!K.is<std::string>())
        {
            continue;
        }
        const std::string key = K.as<std::string>();

        if (V.is<bool>())
        {
            Property prop;
            prop.key        = key;
            prop.type       = Property::Type::Bool;
            prop.bool_value = V.as<bool>();
            out_properties.push_back(std::move(prop));
        }
        else if (V.get_type() == sol::type::number)
        {
            // sol calls every number an int, lua itself knows whether 0.25 is a float
            lua_State* state = V.lua_state();
            V.push(state);
            const bool is_integer = lua_isinteger(state, -1) != 0;
            lua_pop(state, 1);

            Property prop;
            prop.key = key;
            if (is_integer)
            {
                prop.type      = Property::Type::Integer;
                prop.int_value = V.as<int>();
            }
            else
            {
                prop.type         = Property::Type::Number;
                prop.double_value = V.as<double>();
            }
            out_properties.push_back(std::move(prop));
        }
        else if (V.is<std::string>())
        {
            Property prop;
            prop.key          = key;
            prop.type         = Property::Type::String;
            prop.string_value = V.as<std::string>();
            out_properties.push_back(std::move(prop));
        }
        else
        {
            out_code_members.push_back(key);
        }
    }
}

void Script::SetPropertyBool(const std::string& key, bool value)
{
    if (IsScriptLoaded())
    {
        m_instance->table[key] = value;
    }
}

void Script::SetPropertyInt(const std::string& key, int value)
{
    if (IsScriptLoaded())
    {
        m_instance->table[key] = value;
    }
}

void Script::SetPropertyDouble(const std::string& key, double value)
{
    if (IsScriptLoaded())
    {
        m_instance->table[key] = value;
    }
}

void Script::SetPropertyString(const std::string& key, const std::string& value)
{
    if (IsScriptLoaded())
    {
        m_instance->table[key] = value;
    }
}

void Script::LoadScriptFile(std::string_view path)
{
    if (!FileSystem::Exists(std::string(path)))
    {
        SP_LOG_ERROR("Script file does not exist: %s", std::string(path).c_str());
        return;
    }

    sol::protected_function_result Result = scripting::get_state().safe_script_file(std::string(path.data(), path.size()));
    if (!Result.valid())
    {
        sol::error error = Result;
        SP_LOG_ERROR("Failed to load script %s: %s", std::string(path).c_str(), error.what());
        return;
    }

    sol::object ReturnValue = Result;
    if (!ReturnValue.is<sol::table>())
    {
        SP_LOG_ERROR("Script must return a table: %s", std::string(path).c_str());
        return;
    }

    file_path.assign(path.data(), path.size());

    m_instance->table = ReturnValue;

}

void Script::Initialize()
{
    invoke_lifecycle(m_instance->table, "Initialize", GetEntity(), file_path);
}

void Script::Start()
{
    invoke_lifecycle(m_instance->table, "Start", GetEntity(), file_path);
}

void Script::Stop()
{
    invoke_lifecycle(m_instance->table, "Stop", GetEntity(), file_path);
}

void Script::Remove()
{
    invoke_lifecycle(m_instance->table, "Remove", GetEntity(), file_path);
}

void Script::PreTick()
{
    if (!is_simulation_active()) return;
    invoke_lifecycle(m_instance->table, "PreTick", GetEntity(), file_path);
}

void Script::Tick()
{
    SP_PROFILE_CPU();
    if (!is_simulation_active()) return;
    invoke_lifecycle(m_instance->table, "Tick", GetEntity(), file_path);
}

void Script::Save(pugi::xml_node& node)
{
    node.append_attribute("file_path") = file_path.c_str();

    sol::table& script = m_instance->table;
    if (script.valid())
    {
        sol::protected_function TickFunction = script["Save"];
        if (TickFunction.valid())
        {
            sol::protected_function_result Result = TickFunction(script, GetEntity());
            if (!Result.valid())
            {
                sol::error Error = Result;
                SP_LOG_ERROR("[LUA SCRIPT ERROR] - %s", Error.what())
                save_lua_table(node, script);
            }
            else
            {
                save_lua_table(node, script);

                sol::object ReturnValue = Result;
                if (ReturnValue.is<sol::table>())
                {
                    save_lua_table(node, ReturnValue.as<sol::table>());
                }
            }
        }
        else
        {
            save_lua_table(node, script);
        }
    }
}

void Script::Load(pugi::xml_node& node)
{
    // during a bulk world load entities load across the thread pool, lua is single threaded so the actual
    // script execution is queued and run on the main thread once entities are published
    if (World::IsDeferringScriptInit())
    {
        // light configuring scripts run first so the scene is lit while heavier builder scripts populate it
        int order = GetEntity() && GetEntity()->GetComponent<Light>() ? 0 : 1;

        // own a copy, prefab files, clones and undo load from documents that die before the init runs
        std::shared_ptr<pugi::xml_document> document = std::make_shared<pugi::xml_document>();
        document->append_copy(node);
        World::AddDeferredScriptInit(order, [this, serial = m_serial, document]()
        {
            if (!is_script_alive(this, serial))
            {
                return;
            }

            pugi::xml_node node_copy = document->first_child();
            LoadInternal(node_copy);
        });
        return;
    }

    LoadInternal(node);
}

void Script::LoadInternal(pugi::xml_node& node)
{
    file_path        = node.attribute("file_path").as_string("N/A");
    LoadScriptFile(file_path);

    sol::table& script = m_instance->table;
    if (script.valid())
    {
        sol::table saved_data = scripting::get_state().create_table();
        for (pugi::xml_attribute attr = node.first_attribute(); attr; attr = attr.next_attribute())
        {
            std::string attr_name = attr.name();
            if (attr_name != "file_path")
            {
                saved_data[attr_name] = attr.value();
            }
        }

        for (auto& [key, value] : script)
        {
            if (!key.is<std::string>())
            {
                continue;
            }

            std::string key_name = key.as<std::string>();
            auto attr = node.attribute(key_name.c_str());
            if (attr.empty())
            {
                continue;
            }

            if (value.get_type() == sol::type::number)
            {
                // whole numbers stay lua integers, anything with a fraction or exponent stays a double
                const std::string text = attr.as_string();
                if (text.find_first_of(".eEnN") != std::string::npos)
                {
                    script[key_name] = attr.as_double();
                    saved_data[key_name] = attr.as_double();
                }
                else
                {
                    script[key_name] = attr.as_llong();
                    saved_data[key_name] = attr.as_llong();
                }
            }
            else if (value.is<bool>())
            {
                script[key_name] = attr.as_bool();
                saved_data[key_name] = attr.as_bool();
            }
            else if (value.is<std::string>())
            {
                script[key_name] = attr.as_string();
                saved_data[key_name] = attr.as_string();
            }
        }

        // run the load-time builder hook now that the script file and its properties are in place
        sol::protected_function InitializeFunction = script["Initialize"];
        if (InitializeFunction.valid())
        {
            sol::protected_function_result Result = InitializeFunction(script, GetEntity());
            if (!Result.valid())
            {
                sol::error Error = Result;
                SP_LOG_ERROR("[LUA SCRIPT ERROR] - %s", Error.what())
            }
        }

        sol::protected_function TickFunction = script["Load"];
        if (TickFunction.valid())
        {
            sol::protected_function_result Result = TickFunction(script, GetEntity(), saved_data);
            if (!Result.valid())
            {
                sol::error Error = Result;
                SP_LOG_ERROR("[LUA SCRIPT ERROR] - %s", Error.what())
            }
        }
    }
}
