/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../../profiling/profiler.h"
#include "script.h"
#include "../../scripting/luau.h"
#include "../../../third_party/pugixml/pugixml.hpp"
#include "world/entity.h"
#include "world/world.h"
#include "light.h"
#include "../../scripting/scripting.h"
#include <cmath>
#include <limits>

using namespace spartan;
namespace luau = spartan::scripting::luau;

struct Script::ScriptInstance
{
    luau::Table table;
};

namespace
{
    template <typename... Args>
    luau::Value invoke_lifecycle(luau::Table& script, const char* callback, Entity* entity, const std::string& path, const Args&... args)
    {
        if (!script.valid())
        {
            return {};
        }

        luau::Function function = script.get<luau::Function>(callback);
        if (!function.valid())
        {
            return {};
        }

        luau::Result result = function(script, entity, args...);
        if (!result.valid())
        {
            SP_LOG_ERROR("Luau %s failed (%s, entity %llu): %s", callback, path.c_str(),
                static_cast<unsigned long long>(entity->GetObjectId()), result.error.c_str());
            return {};
        }
        return std::move(result.value);
    }

    bool is_simulation_active()
    {
        return Engine::IsPlayingUnpaused();
    }

    void save_lua_value(pugi::xml_node& node, const std::string& key_name, const luau::Value& value)
    {
        if (key_name.empty() || key_name == "file_path" || !(value.is<double>() || value.is<bool>() || value.is<std::string>()))
        {
            return;
        }

        pugi::xml_attribute attr = node.attribute(key_name.c_str());
        if (!attr)
        {
            attr = node.append_attribute(key_name.c_str());
        }

        if (value.is<double>())
        {
            attr.set_value(value.as<double>(), 15);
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

    void save_lua_table(pugi::xml_node& node, const luau::Table& table)
    {
        table.for_each([&](const luau::Value& key, const luau::Value& value)
        {
            if (key.is<std::string>())
            {
                save_lua_value(node, key.as<std::string>(), value);
            }
        });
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

luau::Table& Script::GetScriptTable()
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

    m_instance->table.for_each([&](const luau::Value& key, const luau::Value& value)
    {
        if (!key.is<std::string>())
        {
            return;
        }

        Property prop;
        prop.key = key.as<std::string>();
        if (value.is<bool>())
        {
            prop.type       = Property::Type::Bool;
            prop.bool_value = value.as<bool>();
        }
        else if (value.is<double>())
        {
            // Luau numbers share one representation. Only use the integer widget for an exact fit.
            const double number = value.as<double>();
            if (number >= std::numeric_limits<int>::min() && number <= std::numeric_limits<int>::max() && std::trunc(number) == number)
            {
                prop.type      = Property::Type::Integer;
                prop.int_value = static_cast<int>(number);
            }
            else
            {
                prop.type         = Property::Type::Number;
                prop.double_value = number;
            }
        }
        else if (value.is<std::string>())
        {
            prop.type         = Property::Type::String;
            prop.string_value = value.as<std::string>();
        }
        else
        {
            out_code_members.push_back(std::move(prop.key));
            return;
        }
        out_properties.push_back(std::move(prop));
    });
}

void Script::SetPropertyBool(const std::string& key, bool value)
{
    if (IsScriptLoaded())
    {
        m_instance->table.set(key, value);
    }
}

void Script::SetPropertyInt(const std::string& key, int value)
{
    if (IsScriptLoaded())
    {
        m_instance->table.set(key, value);
    }
}

void Script::SetPropertyDouble(const std::string& key, double value)
{
    if (IsScriptLoaded())
    {
        m_instance->table.set(key, value);
    }
}

void Script::SetPropertyString(const std::string& key, const std::string& value)
{
    if (IsScriptLoaded())
    {
        m_instance->table.set(key, value);
    }
}

void Script::LoadScriptFile(std::string_view path)
{
    const std::string script_path(path);
    if (!FileSystem::Exists(script_path))
    {
        SP_LOG_ERROR("Script file does not exist: %s", script_path.c_str());
        return;
    }

    luau::Result result = luau::run_file(scripting::get_state(), script_path);
    if (!result.valid())
    {
        SP_LOG_ERROR("Failed to load script %s: %s", script_path.c_str(), result.error.c_str());
        return;
    }

    if (!result.value.is<luau::Table>())
    {
        SP_LOG_ERROR("Script must return a table: %s", script_path.c_str());
        return;
    }

    auto table = result.value.as<luau::Table>();
    if (table.read_only())
    {
        SP_LOG_ERROR("Script properties require a writable table: %s", script_path.c_str());
        return;
    }
    file_path         = script_path;
    m_instance->table = std::move(table);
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

    luau::Table& script = m_instance->table;
    if (script.valid())
    {
        luau::Value saved = invoke_lifecycle(script, "Save", GetEntity(), file_path);
        save_lua_table(node, script);
        if (saved.is<luau::Table>())
        {
            save_lua_table(node, saved.as<luau::Table>());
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
    file_path = node.attribute("file_path").as_string("N/A");
    LoadScriptFile(file_path);

    luau::Table& script = m_instance->table;
    if (!script.valid())
    {
        return;
    }

    luau::Table saved_data = luau::create_table(scripting::get_state());
    for (pugi::xml_attribute attr = node.first_attribute(); attr; attr = attr.next_attribute())
    {
        const std::string key = attr.name();
        if (key == "file_path")
        {
            continue;
        }

        // Script defaults supply the types. Extra fields from Save are passed to Load as strings.
        const luau::Value value = script.get<luau::Value>(key);
        if (value.is<double>())
        {
            script.set(key, attr.as_double());
            saved_data.set(key, attr.as_double());
        }
        else if (value.is<bool>())
        {
            script.set(key, attr.as_bool());
            saved_data.set(key, attr.as_bool());
        }
        else
        {
            if (value.is<std::string>())
            {
                script.set(key, attr.value());
            }
            saved_data.set(key, attr.value());
        }
    }

    invoke_lifecycle(script, "Initialize", GetEntity(), file_path);
    invoke_lifecycle(script, "Load", GetEntity(), file_path, saved_data);
}
