/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

struct lua_State;

namespace spartan
{
    class Component;
}

namespace spartan::scripting
{
    namespace luau { class Value; }

    // Return nil for components that have no script binding.
    luau::Value to_lua(lua_State* state, Component* component);

    void register_math(lua_State* state);
    void register_math_rotation(lua_State* state);
    void register_entity(lua_State* state);
    void register_components(lua_State* state);
    void register_components_world(lua_State* state);
    void register_components_rendering(lua_State* state);
    void register_components_effects(lua_State* state);
    void register_components_physics(lua_State* state);
    void register_world_helpers(lua_State* state);
    void register_world(lua_State* state);
    void register_world_systems(lua_State* state);
    void register_hud(lua_State* state);
    void register_network(lua_State* state);
    void register_radio(lua_State* state);
    void register_car_tuning(lua_State* state);
    void clear_car_tuning();

    // Extends Physics after register_components has created the type.
    void register_car_physics(lua_State* state);
}
