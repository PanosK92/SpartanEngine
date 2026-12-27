/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===================================
#include "mcp_commands_common.h"
#include "../math/vector2.h"
#include "../world/components/camera.h"
#include "../world/components/particle_system.h"
#include "../world/components/physics.h"
#include "../world/components/text3d.h"
#include <optional>
#include <string>
#include <vector>
//==============================================

// names and values shared by the component files
namespace spartan::mcp_components
{
    // indexed by ClothPinMode
    const char* const cloth_pin_mode_names[] = { "edge", "opposite_edges", "border", "none" };

    std::optional<Text3DAlignment> text_3d_alignment_from_name(const std::string& name);
    std::string json_string_array(const std::vector<std::string>& values);
    std::string json_vector2(const math::Vector2& value);
    std::string json_color(const Color& value);
    std::string json_matrix(const math::Matrix& value);
    bool parse_matrix(const std::string& value, math::Matrix& result);
    bool parse_bounding_box(const std::string& value, math::BoundingBox& result);
    std::string attribute_property_name(const Attribute& attribute);
    bool attribute_matches_property(const Attribute& attribute, const std::string& property);
    std::string projection_type_to_name(ProjectionType type);
    std::optional<ProjectionType> projection_type_from_name(const std::string& name);
    std::string spline_attach_mode_to_name(SplineAttachMode mode);
    std::optional<SplineAttachMode> spline_attach_mode_from_name(const std::string& name);
    std::string text_3d_alignment_to_name(const Text3DAlignment alignment);
    std::optional<SplineFollowMode> spline_follow_mode_from_name(const std::string& name);
    std::optional<ParticlePreset> particle_preset_from_name(const std::string& name);
    std::optional<PhysicsForce> physics_force_from_name(const std::string& name);
}
