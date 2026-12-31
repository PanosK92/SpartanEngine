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
#include "mcp_component_values.h"
#include "../geometry/mesh.h"
#include "../math/vector2.h"
#include "../resource/resource_cache.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/particle_system.h"
#include "../world/components/physics.h"
#include "../world/components/spline_follower.h"
#include "../world/components/text3d.h"
#include <cctype>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>
//==============================================

// the names and values components use, read from and written as text
namespace spartan::mcp_components
{
    using namespace mcp_common;

    namespace
    {
        std::string camel_to_snake(const std::string& value)
        {
            std::string result;
            for (size_t i = 0; i < value.size(); i++)
            {
                const unsigned char c = static_cast<unsigned char>(value[i]);
                if (std::isupper(c))
                {
                    if (i != 0 && !result.empty() && result.back() != '_' && (std::islower(static_cast<unsigned char>(value[i - 1])) || std::isdigit(static_cast<unsigned char>(value[i - 1]))))
                    {
                        result.push_back('_');
                    }
                    result.push_back(static_cast<char>(std::tolower(c)));
                }
                else
                {
                    result.push_back(static_cast<char>(c));
                }
            }

            return result;
        }
    }

    std::optional<Text3DAlignment>
    text_3d_alignment_from_name(const std::string& name)
    {
        const std::string normalized = to_lower_copy(name);
        if (normalized == "left" || normalized == "0")
        {
            return Text3DAlignment::Left;
        }
        if (normalized == "center" || normalized == "1")
        {
            return Text3DAlignment::Center;
        }
        if (normalized == "right" || normalized == "2")
        {
            return Text3DAlignment::Right;
        }

        return std::nullopt;
    }

    std::string json_string_array(const std::vector<std::string>& values)
    {
        std::string json = "[";
        for (size_t i = 0; i < values.size(); i++)
        {
            if (i != 0)
            {
                json += ",";
            }
            json += json_string(values[i]);
        }
        json += "]";
        return json;
    }

    std::string json_vector2(const math::Vector2& value)
    {
        return "[" + json_number(value.x) + "," + json_number(value.y) + "]";
    }

    std::string json_quaternion(const math::Quaternion& value)
    {
        return "[" + json_number(value.x) + "," + json_number(value.y) + "," + json_number(value.z) + "," + json_number(value.w) + "]";
    }

    std::string json_color(const Color& value)
    {
        return "[" + json_number(value.r) + "," + json_number(value.g) + "," + json_number(value.b) + "," + json_number(value.a) + "]";
    }

    std::string json_matrix(const math::Matrix& value)
    {
        return "["
            + json_number(value.m00) + "," + json_number(value.m01) + "," + json_number(value.m02) + "," + json_number(value.m03) + ","
            + json_number(value.m10) + "," + json_number(value.m11) + "," + json_number(value.m12) + "," + json_number(value.m13) + ","
            + json_number(value.m20) + "," + json_number(value.m21) + "," + json_number(value.m22) + "," + json_number(value.m23) + ","
            + json_number(value.m30) + "," + json_number(value.m31) + "," + json_number(value.m32) + "," + json_number(value.m33) + "]";
    }

    bool parse_quaternion(const std::string& value, math::Quaternion& result)
    {
        std::vector<float> values;
        if (!parse_float_list(value, values, 4))
        {
            return false;
        }

        result = math::Quaternion(values[0], values[1], values[2], values[3]);
        return result.IsFinite();
    }

    bool parse_matrix(const std::string& value, math::Matrix& result)
    {
        std::vector<float> values;
        if (!parse_float_list(value, values, 16))
        {
            return false;
        }

        result = math::Matrix(values.data());
        return true;
    }

    bool parse_bounding_box(const std::string& value, math::BoundingBox& result)
    {
        std::vector<float> values;
        if (!parse_float_list(value, values, 6))
        {
            return false;
        }

        const math::Vector3 min(values[0], values[1], values[2]);
        const math::Vector3 max(values[3], values[4], values[5]);
        if (!min.IsFinite() || !max.IsFinite())
        {
            return false;
        }

        result = math::BoundingBox(min, max);
        return true;
    }

    bool parse_color(const std::string& value, Color& result)
    {
        std::vector<float> values;
        if (!parse_float_list(value, values, 3))
        {
            values.clear();
            if (!parse_float_list(value, values, 4))
            {
                return false;
            }
        }

        result = values.size() == 3 ? Color(values[0], values[1], values[2], 1.0f) : Color(values[0], values[1], values[2], values[3]);
        return std::isfinite(result.r) && std::isfinite(result.g) && std::isfinite(result.b) && std::isfinite(result.a);
    }

    std::optional<MeshType> mesh_type_from_name(const std::string& name)
    {
        const std::string normalized = to_lower_copy(name);
        if (normalized == "cube" || normalized == "box" || normalized == "standard_cube")
        {
            return MeshType::Cube;
        }
        if (normalized == "quad" || normalized == "plane" || normalized == "standard_quad")
        {
            return MeshType::Quad;
        }
        if (normalized == "sphere" || normalized == "ball" || normalized == "standard_sphere")
        {
            return MeshType::Sphere;
        }
        if (normalized == "cylinder" || normalized == "standard_cylinder")
        {
            return MeshType::Cylinder;
        }
        if (normalized == "cone" || normalized == "standard_cone")
        {
            return MeshType::Cone;
        }

        return std::nullopt;
    }

    std::optional<BodyType> body_type_from_name(const std::string& name)
    {
        if (name == "box")
        {
            return BodyType::Box;
        }
        if (name == "sphere")
        {
            return BodyType::Sphere;
        }
        if (name == "plane")
        {
            return BodyType::Plane;
        }
        if (name == "capsule")
        {
            return BodyType::Capsule;
        }
        if (name == "mesh")
        {
            return BodyType::Mesh;
        }
        if (name == "mesh_convex")
        {
            return BodyType::MeshConvex;
        }
        if (name == "controller")
        {
            return BodyType::Controller;
        }
        if (name == "vehicle")
        {
            return BodyType::Custom;
        }
        if (name == "cloth")
        {
            return BodyType::Cloth;
        }
        if (name == "heightfield")
        {
            return BodyType::Heightfield;
        }

        return std::nullopt;
    }

    std::string body_type_to_name(BodyType type)
    {
        switch (type)
        {
        case BodyType::Box:
            return "box";
        case BodyType::Sphere:
            return "sphere";
        case BodyType::Plane:
            return "plane";
        case BodyType::Capsule:
            return "capsule";
        case BodyType::Mesh:
            return "mesh";
        case BodyType::MeshConvex:
            return "mesh_convex";
        case BodyType::Controller:
            return "controller";
        case BodyType::Custom:
            return "vehicle";
        case BodyType::Cloth:
            return "cloth";
        case BodyType::Heightfield:
            return "heightfield";
        default:
            return "unknown";
        }
    }

    std::optional<LightType> light_type_from_name(const std::string& name)
    {
        if (name == "directional")
        {
            return LightType::Directional;
        }
        if (name == "point")
        {
            return LightType::Point;
        }
        if (name == "spot")
        {
            return LightType::Spot;
        }
        if (name == "area")
        {
            return LightType::Area;
        }

        return std::nullopt;
    }

    std::string light_type_to_name(LightType type)
    {
        switch (type)
        {
        case LightType::Directional:
            return "directional";
        case LightType::Point:
            return "point";
        case LightType::Spot:
            return "spot";
        case LightType::Area:
            return "area";
        default:
            return "unknown";
        }
    }

    std::optional<ComponentType> component_type_from_name(const std::string& name)
    {
        #define X(type, str) \
            if (name == #str) \
            { \
                return ComponentType::type; \
            }
        SP_COMPONENT_LIST
        #undef X

        return std::nullopt;
    }

    std::string attribute_property_name(const Attribute& attribute)
    {
        if (attribute.name.rfind("m_", 0) == 0)
        {
            return attribute.name.substr(2);
        }
        if (attribute.name.rfind("Get", 0) == 0 && attribute.name.size() > 3)
        {
            return camel_to_snake(attribute.name.substr(3));
        }

        return camel_to_snake(attribute.name);
    }

    bool attribute_matches_property(const Attribute& attribute, const std::string& property)
    {
        const std::string query = to_lower_copy(property);
        return query == to_lower_copy(attribute.name) || query == to_lower_copy(attribute_property_name(attribute));
    }

    std::string projection_type_to_name(ProjectionType type)
    {
        return type == Projection_Orthographic ? "orthographic" : "perspective";
    }

    std::optional<ProjectionType> projection_type_from_name(const std::string& name)
    {
        if (name == "perspective" || name == "0")
        {
            return Projection_Perspective;
        }
        if (name == "orthographic" || name == "1")
        {
            return Projection_Orthographic;
        }

        return std::nullopt;
    }

    std::string spline_attach_mode_to_name(SplineAttachMode mode)
    {
        switch (mode)
        {
        case SplineAttachMode::None:
            return "none";
        case SplineAttachMode::Centerline:
            return "centerline";
        case SplineAttachMode::LeftEdge:
            return "left_edge";
        case SplineAttachMode::RightEdge:
            return "right_edge";
        case SplineAttachMode::LeftOuter:
            return "left_outer";
        case SplineAttachMode::RightOuter:
            return "right_outer";
        default:
            return "unknown";
        }
    }

    std::optional<SplineAttachMode> spline_attach_mode_from_name(const std::string& name)
    {
        if (name == "none" || name == "0")
        {
            return SplineAttachMode::None;
        }
        if (name == "centerline" || name == "1")
        {
            return SplineAttachMode::Centerline;
        }
        if (name == "left_edge" || name == "2")
        {
            return SplineAttachMode::LeftEdge;
        }
        if (name == "right_edge" || name == "3")
        {
            return SplineAttachMode::RightEdge;
        }
        if (name == "left_outer" || name == "4")
        {
            return SplineAttachMode::LeftOuter;
        }
        if (name == "right_outer" || name == "5")
        {
            return SplineAttachMode::RightOuter;
        }

        return std::nullopt;
    }

    std::string text_3d_alignment_to_name(const Text3DAlignment alignment)
    {
        switch (alignment)
        {
        case Text3DAlignment::Left:
            return "left";
        case Text3DAlignment::Center:
            return "center";
        case Text3DAlignment::Right:
            return "right";
        default:
            return "unknown";
        }
    }

    std::optional<SplineFollowMode> spline_follow_mode_from_name(const std::string& name)
    {
        if (name == "clamp" || name == "0")
        {
            return SplineFollowMode::Clamp;
        }
        if (name == "loop" || name == "1")
        {
            return SplineFollowMode::Loop;
        }
        if (name == "ping_pong" || name == "2")
        {
            return SplineFollowMode::PingPong;
        }

        return std::nullopt;
    }

    std::optional<ParticlePreset> particle_preset_from_name(const std::string& name)
    {
        if (name == "custom" || name == "0")
        {
            return ParticlePreset::Custom;
        }
        if (name == "fire" || name == "1")
        {
            return ParticlePreset::Fire;
        }
        if (name == "smoke" || name == "2")
        {
            return ParticlePreset::Smoke;
        }
        if (name == "steam" || name == "3")
        {
            return ParticlePreset::Steam;
        }
        if (name == "sparks" || name == "4")
        {
            return ParticlePreset::Sparks;
        }
        if (name == "dust" || name == "5")
        {
            return ParticlePreset::Dust;
        }
        if (name == "snow" || name == "6")
        {
            return ParticlePreset::Snow;
        }
        if (name == "rain" || name == "7")
        {
            return ParticlePreset::Rain;
        }
        if (name == "confetti" || name == "8")
        {
            return ParticlePreset::Confetti;
        }
        if (name == "fireflies" || name == "9")
        {
            return ParticlePreset::Fireflies;
        }
        if (name == "blood" || name == "10")
        {
            return ParticlePreset::Blood;
        }
        if (name == "magic" || name == "11")
        {
            return ParticlePreset::Magic;
        }
        if (name == "explosion" || name == "12")
        {
            return ParticlePreset::Explosion;
        }
        if (name == "waterfall" || name == "13")
        {
            return ParticlePreset::Waterfall;
        }
        if (name == "embers" || name == "14")
        {
            return ParticlePreset::Embers;
        }
        if (name == "tire_smoke" || name == "tiresmoke" || name == "15")
        {
            return ParticlePreset::TireSmoke;
        }
        if (name == "exhaust" || name == "16")
        {
            return ParticlePreset::Exhaust;
        }

        return std::nullopt;
    }

    std::optional<PhysicsForce> physics_force_from_name(const std::string& name)
    {
        if (name == "constant" || name == "force" || name == "0")
        {
            return PhysicsForce::Constant;
        }
        if (name == "impulse" || name == "1")
        {
            return PhysicsForce::Impulse;
        }

        return std::nullopt;
    }

    std::shared_ptr<IResource> get_resource_shared_by_name_or_path(const std::string& name_or_path, ResourceType type)
    {
        for (const std::shared_ptr<IResource>& resource : ResourceCache::GetResourcesSnapshot())
        {
            if (!resource || (type != ResourceType::Max && resource->GetResourceType() != type))
            {
                continue;
            }

            if (resource->GetObjectName() == name_or_path || resource->GetResourceFilePath() == name_or_path)
            {
                return resource;
            }
        }

        return nullptr;
    }
}
