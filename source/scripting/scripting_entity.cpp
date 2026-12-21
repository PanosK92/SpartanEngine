/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include "scripting.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../world/entity.h"
#include "../rendering/materials/material.h"
#include "../resource/resource_cache.h"
#include "../geometry/mesh.h"
//======================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    void register_entity(lua_State* State)
    {
        visual::usertype<Entity>(State, "Entity",
            "GetComponent", [](Entity* Self, ComponentType Type) -> luau::Value
            {
                return to_lua(get_state(), Self->GetComponentByType(Type));
            },
            "AddComponent", [](Entity* Self, ComponentType Type) -> luau::Value
            {
                return to_lua(get_state(), Self->AddComponent(Type));
            },
            "RemoveComponent", [](Entity* Self, ComponentType Type)
            {
                Self->RemoveComponentByType(Type);
            },
            "ForEachChild",    [](Entity* Self, const luau::Function& Callback)
            {
                for (Entity* Child : Self->GetChildren())
                {
                    if (auto result = Callback(Child); !result.valid())
                        throw std::runtime_error(result.error);
                }
            },
            "ForEachDescendant", [](Entity* Self, const luau::Function& Callback)
            {
                std::vector<Entity*> descendants;
                Self->GetDescendants(&descendants);
                for (Entity* descendant : descendants)
                {
                    if (auto result = Callback(descendant); !result.valid())
                        throw std::runtime_error(result.error);
                }
            },
            "GetDescendants", [](Entity* Self) -> luau::Table
            {
                lua_State* lua = get_state();
                auto result = luau::create_table(lua);
                std::vector<Entity*> descendants;
                Self->GetDescendants(&descendants);
                for (size_t i = 0; i < descendants.size(); i++)
                {
                    result.set(i + 1, descendants[i]);
                }
                return result;
            },

            "GetAllComponents", [](Entity* self)
            {
                // Keep the fixed component slots (Lua indices start at one).
                auto components = luau::create_table(get_state(), static_cast<int>(ComponentType::Max));
                for (uint32_t i = 0; i < static_cast<uint32_t>(ComponentType::Max); ++i)
                {
                    if (Component* component = self->GetComponentByType(static_cast<ComponentType>(i)))
                        components.set(i + 1, to_lua(get_state(), component));
                }
                return components;
            },
            "GetComponentCount",        &Entity::GetComponentCount,
            "GetName",                  &Entity::GetObjectName,
            "HasTag",                   &Entity::HasTag,
            "GetTagValue", [](Entity* self, const std::string& prefix) -> std::optional<std::string>
            {
                for (const std::string& tag : self->GetTags())
                    if (tag.starts_with(prefix)) return tag.substr(prefix.size());
                return std::nullopt;
            },
            "SetName",                  &Entity::SetObjectName,
            "GetObjectSize",            &Entity::GetObjectSize,
            // return as string so lua does not lose uint64 precision
            "GetObjectID", [](Entity* self) -> std::string
            {
                return self ? std::to_string(self->GetObjectId()) : "0";
            },

            "Clone",                    &Entity::Clone,
            "IsActive",                 &Entity::IsActive,
            "GetActive",                &Entity::GetActive,
            "SetActive",                &Entity::SetActive,
            "IsDynamic",                &Entity::IsDynamic,
            "GetChildren", [](Entity* Self) -> luau::Table
            {
                lua_State* lua = get_state();
                auto result = luau::create_table(lua);
                const std::vector<Entity*> children = Self->GetChildren();
                for (size_t i = 0; i < children.size(); i++)
                {
                    result.set(i + 1, children[i]);
                }
                return result;
            },
            // Keep source order and include tagged events even outside the active radius.
            "GetNearbyChildren", [](Entity* self, const Vector3& center, float radius, std::optional<std::string> always_include) -> luau::Table
            {
                auto result = luau::create_table(get_state());
                const float limit = radius * radius;
                size_t count = 0;
                for (Entity* child : self->GetChildren())
                {
                    if ((child->IsActive() && Vector3::DistanceSquared(child->GetPosition(), center) <= limit) ||
                        (always_include && child->HasTag(*always_include)))
                        result.set(++count, child);
                }
                return result;
            },
            "HasChildren",              &Entity::HasChildren,
            "SetParent",                &Entity::SetParent,
            "GetParent",                &Entity::GetParent,
            "GetChildByName",           &Entity::GetChildByName,
            "GetChildByIndex",          &Entity::GetChildByIndex,
            "GetChildrenCount",         &Entity::GetChildrenCount,
            "GetDescendantByName",      &Entity::GetDescendantByName,
            "IsDescendantOf",           &Entity::IsDescendantOf,

            "Translate",                &Entity::Translate,
            "Rotate",                   &Entity::Rotate,

            "IsTransient",              &Entity::IsTransient,
            "SetTransient",             &Entity::SetTransient,

            "GetUp",                    &Entity::GetUp,
            "GetDown",                  &Entity::GetDown,
            "GetForward",               &Entity::GetForward,
            "GetBackward",              &Entity::GetBackward,
            "GetRight",                 &Entity::GetRight,
            "GetLeft",                  &Entity::GetLeft,

            "GetPosition",              &Entity::GetPosition,
            "GetPositionLocal",         &Entity::GetPositionLocal,
            "SetPosition",              &Entity::SetPosition,
            "SetPositionLocal",         &Entity::SetPositionLocal,

            "GetRotation",              &Entity::GetRotation,
            "GetRotationLocal",         &Entity::GetRotationLocal,
            "SetRotation",              &Entity::SetRotation,
            "SetRotationLocal",         &Entity::SetRotationLocal,

            "GetScale",                 &Entity::GetScale,
            "GetScaleLocal",            &Entity::GetScaleLocal,
            "SetScale",                 &Entity::SetScale,
            "SetScaleLocal",            &Entity::SetScaleLocal
        );
    }

    void register_world_helpers(lua_State* state)
    {
        // material texture types
        visual::enumeration<MaterialTextureType>(state, "MaterialTextureType", {
            {"Color",     MaterialTextureType::Color},
            {"Roughness", MaterialTextureType::Roughness},
            {"Metalness", MaterialTextureType::Metalness},
            {"Normal",    MaterialTextureType::Normal},
            {"Occlusion", MaterialTextureType::Occlusion},
            {"Emission",  MaterialTextureType::Emission},
            {"Height",    MaterialTextureType::Height},
            {"AlphaMask", MaterialTextureType::AlphaMask},
            {"Packed",    MaterialTextureType::Packed}
        });

        // material properties (subset commonly needed by builders)
        visual::enumeration<MaterialProperty>(state, "MaterialProperty", {
            {"ColorR",                     MaterialProperty::ColorR},
            {"ColorG",                     MaterialProperty::ColorG},
            {"ColorB",                     MaterialProperty::ColorB},
            {"WorldSpaceUv",               MaterialProperty::WorldSpaceUv},
            {"Tessellation",               MaterialProperty::Tessellation},
            {"Roughness",                  MaterialProperty::Roughness},
            {"Metalness",                  MaterialProperty::Metalness},
            {"Normal",                     MaterialProperty::Normal},
            {"Height",                     MaterialProperty::Height},
            {"Clearcoat",                  MaterialProperty::Clearcoat},
            {"Clearcoat_Roughness",        MaterialProperty::Clearcoat_Roughness},
            {"SubsurfaceScattering",       MaterialProperty::SubsurfaceScattering},
            {"SubsurfaceRadius",           MaterialProperty::SubsurfaceRadius},
            {"SubsurfaceColorR",           MaterialProperty::SubsurfaceColorR},
            {"SubsurfaceColorG",           MaterialProperty::SubsurfaceColorG},
            {"SubsurfaceColorB",           MaterialProperty::SubsurfaceColorB},
            {"EmissiveFromAlbedo",         MaterialProperty::EmissiveFromAlbedo},
            {"EmissiveColorR",             MaterialProperty::EmissiveColorR},
            {"EmissiveColorG",             MaterialProperty::EmissiveColorG},
            {"EmissiveColorB",             MaterialProperty::EmissiveColorB},
            {"EmissiveIntensity",          MaterialProperty::EmissiveIntensity},
            {"TextureTilingX",             MaterialProperty::TextureTilingX},
            {"TextureTilingY",             MaterialProperty::TextureTilingY},
            {"IsTerrain",                  MaterialProperty::IsTerrain},
            {"IsGrassBlade",               MaterialProperty::IsGrassBlade},
            {"IsFoliage",                  MaterialProperty::IsFoliage},
            {"IsHair",                     MaterialProperty::IsHair},
            {"IsFlower",                   MaterialProperty::IsFlower},
            {"WindAnimation",              MaterialProperty::WindAnimation},
            {"ColorVariationFromInstance", MaterialProperty::ColorVariationFromInstance},
            {"IsWater",                    MaterialProperty::IsWater},
            {"MotionBlurRadial",           MaterialProperty::MotionBlurRadial},
            {"IsSkidMark",                 MaterialProperty::IsSkidMark},
            {"TerrainBlend",               MaterialProperty::TerrainBlend},
            {"TerrainBlendSharpness",      MaterialProperty::TerrainBlendSharpness},
            {"CullMode",                   MaterialProperty::CullMode}
        });

        visual::usertype<Material>(state, "Material",
            "New",             []() { return make_shared<Material>(); },
            "SetProperty",     &Material::SetProperty,
            "SetPropertyRuntime", &Material::SetPropertyRuntime,
            "GetProperty",     &Material::GetProperty,
            "SetColor",        [](Material& self, float r, float g, float b, float a) { self.SetColor(Color(r, g, b, a)); },
            "SetTexture",      [](Material& self, MaterialTextureType type, const string& path, std::optional<int> slot)
            {
                self.SetTexture(type, path, static_cast<uint8_t>(slot.value_or(0)));
            },
            "SetResourceName", &Material::SetResourceName
        );

        // resource cache helpers
        visual::table resource_cache(state, "ResourceCache");
        resource_cache["LoadMesh"] = visual::overload(
            [](const string& path) -> Mesh*
            {
                shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(path);
                return mesh ? mesh.get() : nullptr;
            },
            [](const string& path, uint32_t flags) -> Mesh*
            {
                shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(path, flags);
                return mesh ? mesh.get() : nullptr;
            }
        );
    }
}
