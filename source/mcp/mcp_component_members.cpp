/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "mcp_component_members.h"
#include "mcp_component_values.h"
#include "mcp_component_metadata.h"
#include "../geometry/mesh.h"
#include "../math/vector2.h"
#include "../rendering/materials/material.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/particle_system.h"
#include "../world/components/physics.h"
#include "../world/components/spline.h"
#include "../world/components/spline_follower.h"
#include "../world/components/text3d.h"
#include "../world/entity.h"
#include <any>
#include <optional>
#include <string>
#include <typeinfo>
#include <vector>
//==============================================

// component members through the engine's own attributes, so a new member needs no code here
namespace spartan::mcp_components
{
    using namespace mcp_common;

    namespace
    {
        std::string attribute_value_to_json(const std::any& value, const std::string& type_name)
        {
            const std::type_info& type = value.type();

            if (type == typeid(bool))
            {
                return json_bool(std::any_cast<bool>(value));
            }
            if (type == typeid(float))
            {
                return json_number(std::any_cast<float>(value));
            }
            if (type == typeid(double))
            {
                return json_number(std::any_cast<double>(value));
            }
            if (type == typeid(int32_t))
            {
                return std::to_string(std::any_cast<int32_t>(value));
            }
            if (type == typeid(uint32_t))
            {
                return std::to_string(std::any_cast<uint32_t>(value));
            }
            if (type == typeid(uint64_t))
            {
                // as a string, uint64 entity ids survive json parsers that use doubles
                return json_string(std::to_string(std::any_cast<uint64_t>(value)));
            }
            if (type == typeid(std::string))
            {
                return json_string(std::any_cast<std::string>(value));
            }
            if (type == typeid(math::Vector2))
            {
                return json_vector2(std::any_cast<math::Vector2>(value));
            }
            if (type == typeid(math::Vector3))
            {
                return json_vector3(std::any_cast<math::Vector3>(value));
            }
            if (type == typeid(math::Quaternion))
            {
                return json_quaternion(std::any_cast<math::Quaternion>(value));
            }
            if (type == typeid(Color))
            {
                return json_color(std::any_cast<Color>(value));
            }
            if (type == typeid(math::BoundingBox))
            {
                return json_bounding_box(std::any_cast<math::BoundingBox>(value));
            }
            if (type == typeid(math::Matrix))
            {
                return json_matrix(std::any_cast<math::Matrix>(value));
            }
            if (type == typeid(ProjectionType))
            {
                return json_string(projection_type_to_name(std::any_cast<ProjectionType>(value)));
            }
            if (type == typeid(BodyType))
            {
                return json_string(body_type_to_name(std::any_cast<BodyType>(value)));
            }
            if (type == typeid(LightType))
            {
                return json_string(light_type_to_name(std::any_cast<LightType>(value)));
            }
            if (type == typeid(SplineProfile))
            {
                return json_string(spline_profile_to_name(std::any_cast<SplineProfile>(value)));
            }
            if (type == typeid(SplineAttachMode))
            {
                return json_string(spline_attach_mode_to_name(std::any_cast<SplineAttachMode>(value)));
            }
            if (type == typeid(SplineFollowMode))
            {
                return json_string(spline_follow_mode_to_name(std::any_cast<SplineFollowMode>(value)));
            }
            if (type == typeid(Text3DAlignment))
            {
                return json_string(text_3d_alignment_to_name(std::any_cast<Text3DAlignment>(value)));
            }
            if (type == typeid(ParticlePreset))
            {
                return std::to_string(static_cast<uint32_t>(std::any_cast<ParticlePreset>(value)));
            }
            if (type == typeid(ParticleBlendMode))
            {
                return std::to_string(static_cast<uint32_t>(std::any_cast<ParticleBlendMode>(value)));
            }
            if (type == typeid(ParticleLightingMode))
            {
                return std::to_string(static_cast<uint32_t>(std::any_cast<ParticleLightingMode>(value)));
            }
            if (type == typeid(ParticleRenderMode))
            {
                return std::to_string(static_cast<uint32_t>(std::any_cast<ParticleRenderMode>(value)));
            }
            if (type == typeid(Material*))
            {
                Material* material = std::any_cast<Material*>(value);
                return material ? json_string(material->GetObjectName()) : "null";
            }
            if (type == typeid(Mesh*))
            {
                Mesh* mesh = std::any_cast<Mesh*>(value);
                return mesh ? json_string(mesh->GetObjectName()) : "null";
            }
            if (type == typeid(std::vector<Instance>))
            {
                const std::vector<Instance>& instances = std::any_cast<const std::vector<Instance>&>(value);
                return "{\"count\":" + std::to_string(instances.size()) + "}";
            }

            return "{\"unsupported_type\":" + json_string(type_name) + "}";
        }

        bool attribute_type_is_writable(const std::any& value)
        {
            const std::type_info& type = value.type();
            return type == typeid(bool) ||
                type == typeid(float) ||
                type == typeid(double) ||
                type == typeid(int32_t) ||
                type == typeid(uint32_t) ||
                type == typeid(uint64_t) ||
                type == typeid(std::string) ||
                type == typeid(math::Vector2) ||
                type == typeid(math::Vector3) ||
                type == typeid(math::Quaternion) ||
                type == typeid(Color) ||
                type == typeid(math::BoundingBox) ||
                type == typeid(math::Matrix) ||
                type == typeid(ProjectionType) ||
                type == typeid(BodyType) ||
                type == typeid(LightType) ||
                type == typeid(SplineProfile) ||
                type == typeid(SplineAttachMode) ||
                type == typeid(SplineFollowMode) ||
                type == typeid(Text3DAlignment) ||
                type == typeid(ParticlePreset) ||
                type == typeid(ParticleBlendMode) ||
                type == typeid(ParticleLightingMode) ||
                type == typeid(ParticleRenderMode);
        }

        bool parse_attribute_value(const Attribute& attribute, const std::string& value, std::any& parsed, std::string& error)
        {
            const std::type_info& type = attribute.getter().type();

            if (type == typeid(bool))
            {
                bool result = false;
                if (!parse_bool(value, result))
                {
                    error = "invalid bool";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(float))
            {
                float result = 0.0f;
                if (!parse_float(value, result))
                {
                    error = "invalid float";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(double))
            {
                float result = 0.0f;
                if (!parse_float(value, result))
                {
                    error = "invalid double";
                    return false;
                }
                parsed = static_cast<double>(result);
                return true;
            }
            if (type == typeid(int32_t))
            {
                int32_t result = 0;
                if (!parse_int32(value, result))
                {
                    error = "invalid int32";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(uint32_t))
            {
                uint32_t result = 0;
                if (!parse_uint32(value, result))
                {
                    error = "invalid uint32";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(uint64_t))
            {
                uint64_t result = 0;
                if (!parse_uint64(value, result))
                {
                    error = "invalid uint64";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(std::string))
            {
                parsed = value;
                return true;
            }
            if (type == typeid(math::Vector2))
            {
                math::Vector2 result;
                if (!parse_vector2(value, result))
                {
                    error = "invalid vector2";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(math::Vector3))
            {
                math::Vector3 result;
                if (!parse_vector3(value, result))
                {
                    error = "invalid vector3";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(math::Quaternion))
            {
                math::Quaternion result;
                if (!parse_quaternion(value, result))
                {
                    error = "invalid quaternion";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(Color))
            {
                Color result;
                if (!parse_color(value, result))
                {
                    error = "invalid color";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(math::Matrix))
            {
                math::Matrix result;
                if (!parse_matrix(value, result))
                {
                    error = "invalid matrix";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(math::BoundingBox))
            {
                math::BoundingBox result;
                if (!parse_bounding_box(value, result))
                {
                    error = "invalid bounding_box";
                    return false;
                }
                parsed = result;
                return true;
            }
            if (type == typeid(ProjectionType))
            {
                const std::optional<ProjectionType> result = projection_type_from_name(value);
                if (!result)
                {
                    error = "invalid projection";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(BodyType))
            {
                const std::optional<BodyType> result = body_type_from_name(value);
                if (!result)
                {
                    error = "invalid body_type";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(LightType))
            {
                const std::optional<LightType> result = light_type_from_name(value);
                if (!result)
                {
                    error = "invalid light_type";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(SplineProfile))
            {
                const std::optional<SplineProfile> result = spline_profile_from_name(value);
                if (!result)
                {
                    error = "invalid spline_profile";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(SplineAttachMode))
            {
                const std::optional<SplineAttachMode> result = spline_attach_mode_from_name(value);
                if (!result)
                {
                    error = "invalid spline_attach_mode";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(SplineFollowMode))
            {
                const std::optional<SplineFollowMode> result = spline_follow_mode_from_name(value);
                if (!result)
                {
                    error = "invalid spline_follow_mode";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(Text3DAlignment))
            {
                const std::optional<Text3DAlignment> result = text_3d_alignment_from_name(value);
                if (!result)
                {
                    error = "invalid text_3d_alignment";
                    return false;
                }
                parsed = *result;
                return true;
            }
            if (type == typeid(ParticlePreset))
            {
                uint32_t result = 0;
                if (!parse_uint32(value, result) || result >= static_cast<uint32_t>(ParticlePreset::Count))
                {
                    error = "invalid particle_preset";
                    return false;
                }
                parsed = static_cast<ParticlePreset>(result);
                return true;
            }
            if (type == typeid(ParticleBlendMode))
            {
                uint32_t result = 0;
                if (!parse_uint32(value, result) || result >= static_cast<uint32_t>(ParticleBlendMode::Count))
                {
                    error = "invalid particle_blend_mode";
                    return false;
                }
                parsed = static_cast<ParticleBlendMode>(result);
                return true;
            }
            if (type == typeid(ParticleLightingMode))
            {
                uint32_t result = 0;
                if (!parse_uint32(value, result) || result >= static_cast<uint32_t>(ParticleLightingMode::Count))
                {
                    error = "invalid particle_lighting_mode";
                    return false;
                }
                parsed = static_cast<ParticleLightingMode>(result);
                return true;
            }
            if (type == typeid(ParticleRenderMode))
            {
                uint32_t result = 0;
                if (!parse_uint32(value, result) || result >= static_cast<uint32_t>(ParticleRenderMode::Count))
                {
                    error = "invalid particle_render_mode";
                    return false;
                }
                parsed = static_cast<ParticleRenderMode>(result);
                return true;
            }

            error = "member is read-only through MCP";
            return false;
        }

        ComponentMetadata component_member_metadata(const Attribute& attribute)
        {
            const std::any value = attribute.getter();
            ComponentMetadata metadata;
            metadata.property = attribute_property_name(attribute);
            metadata.member   = attribute.name;
            metadata.type     = attribute.type;
            metadata.writable = attribute.writable && attribute_type_is_writable(value);
            if (!metadata.writable)
            {
                metadata.read_only_reason = attribute.writable ? "unsupported member type for component_set" : "member has no authoring setter";
            }

            apply_common_member_metadata(metadata);
            return metadata;
        }
    }

    std::string component_member_names_json(Component* component)
    {
        std::string json = "[";
        bool first = true;

        for (const Attribute& attribute : component->GetAttributes())
        {
            if (!first)
            {
                json += ",";
            }
            first = false;
            json += json_string(attribute_property_name(attribute));
        }

        json += "]";
        return json;
    }

    std::string component_members_to_json(Component* component)
    {
        std::string json = "[";
        bool first = true;

        for (const Attribute& attribute : component->GetAttributes())
        {
            const std::any value = attribute.getter();
            if (!first)
            {
                json += ",";
            }
            first = false;
            json += "{";
            json += "\"property\":" + json_string(attribute_property_name(attribute));
            json += ",\"member\":" + json_string(attribute.name);
            json += ",\"type\":" + json_string(attribute.type);
            json += ",\"writable\":" + json_bool(attribute.writable && attribute_type_is_writable(value));
            json += ",\"value\":" + attribute_value_to_json(value, attribute.type);
            json += "}";
        }

        json += "]";
        return json;
    }

    std::string component_member_metadata_json(Component* component)
    {
        std::string json = "[";
        bool first = true;

        for (const Attribute& attribute : component->GetAttributes())
        {
            if (!first)
            {
                json += ",";
            }
            first = false;
            json += component_metadata_to_json(component_member_metadata(attribute));
        }

        json += "]";
        return json;
    }

    std::string component_member_properties_to_json(Component* component)
    {
        std::string json = "{";
        bool first = true;

        for (const Attribute& attribute : component->GetAttributes())
        {
            const std::any value = attribute.getter();
            if (!first)
            {
                json += ",";
            }
            first = false;
            json += json_string(attribute_property_name(attribute)) + ":" + attribute_value_to_json(value, attribute.type);
        }

        json += "}";
        return json;
    }

    bool set_component_member(Component* component, const std::string& property, const std::string& value, std::string& error)
    {
        for (const Attribute& attribute : component->GetAttributes())
        {
            if (!attribute_matches_property(attribute, property))
            {
                continue;
            }

            if (!attribute.writable)
            {
                error = "member is read-only; use its authored property setter";
                return false;
            }

            std::any parsed;
            if (!parse_attribute_value(attribute, value, parsed, error))
            {
                return false;
            }

            try
            {
                attribute.setter(parsed);
                if (component->GetEntity()) component->GetEntity()->RefreshPreTickGate();
            }
            catch (const std::bad_any_cast&)
            {
                error = "member type mismatch";
                return false;
            }

            return true;
        }

        error = "unknown component property";
        return false;
    }
}
