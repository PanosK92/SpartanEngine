/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================================
#include "pch.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "mcp_component_properties.h"
#include "mcp_component_values.h"
#include "mcp_component_members.h"
#include "../geometry/mesh.h"
#include "../rendering/materials/material.h"
#include "../resource/resource_cache.h"
#include "../world/components/audio_source.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/script.h"
#include "../world/components/text3d.h"
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
//===========================================

// setting one named property on each kind of component
namespace spartan::mcp_components
{
    using namespace mcp_common;

    namespace
    {
        bool set_render_property(Render* render, const std::string& property, const std::string& value, std::string& error)
        {
            if (property == "mesh")
            {
                const std::optional<MeshType> parsed = mesh_type_from_name(value);
                if (!parsed)
                {
                    error = "invalid mesh";
                    return false;
                }
                render->SetMesh(*parsed);
                return true;
            }
            if (property == "material")
            {
                if (render->GetMesh() == nullptr)
                {
                    error = "assign a mesh before assigning a render material";
                    return false;
                }
                return assign_render_material(render, value, error);
            }
            if (property == "default_material")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid default_material";
                    return false;
                }
                if (parsed)
                {
                    render->SetDefaultMaterial();
                }
                return true;
            }
            if (property == "visible")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid visible";
                    return false;
                }
                render->SetVisible(parsed);
                return true;
            }
            if (property == "casts_shadows" || property == "exclude_from_ray_tracing")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid render flag";
                    return false;
                }
                render->SetFlag(property == "casts_shadows" ? RenderFlags::CastsShadows : RenderFlags::ExcludeFromRayTracing, parsed);
                return true;
            }
            if (property == "max_render_distance" || property == "max_shadow_distance")
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid render distance";
                    return false;
                }
                if (property == "max_render_distance")
                {
                    render->SetMaxRenderDistance(parsed);
                }
                else
                {
                    render->SetMaxShadowDistance(parsed);
                }
                return true;
            }

            error = "unsupported render property";
            return false;
        }

        bool set_physics_property(Physics* physics, const std::string& property, const std::string& value, std::string& error)
        {
            if (property == "body_type")
            {
                const std::optional<BodyType> parsed = body_type_from_name(value);
                if (!parsed)
                {
                    error = "invalid body_type";
                    return false;
                }
                physics->SetBodyType(*parsed);
                return true;
            }
            if (property == "static" || property == "kinematic" || property == "enabled")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid physics boolean";
                    return false;
                }
                if (property == "static")
                {
                    physics->SetStatic(parsed);
                }
                else if (property == "kinematic")
                {
                    physics->SetKinematic(parsed);
                }
                else
                {
                    physics->SetEnabled(parsed);
                }
                return true;
            }
            if (property == "mass" || property == "friction" || property == "friction_rolling" || property == "restitution")
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid physics float";
                    return false;
                }
                if (property == "mass")
                {
                    physics->SetMass(parsed);
                }
                else if (property == "friction")
                {
                    physics->SetFriction(parsed);
                }
                else if (property == "friction_rolling")
                {
                    physics->SetFrictionRolling(parsed);
                }
                else
                {
                    physics->SetRestitution(parsed);
                }
                return true;
            }
            if (property == "center_of_mass" || property == "linear_velocity" || property == "angular_velocity")
            {
                math::Vector3 parsed;
                if (!parse_vector3(value, parsed))
                {
                    error = "invalid physics vector";
                    return false;
                }
                if (property == "center_of_mass")
                {
                    physics->SetCenterOfMass(parsed);
                }
                else if (property == "linear_velocity")
                {
                    physics->SetLinearVelocity(parsed);
                }
                else
                {
                    physics->SetAngularVelocity(parsed);
                }
                return true;
            }
            if (property == "cloth_stiffness" || property == "cloth_bending" || property == "cloth_damping" || property == "cloth_iterations")
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid cloth float";
                    return false;
                }
                if (property == "cloth_stiffness")
                {
                    physics->SetClothStiffness(parsed);
                }
                else if (property == "cloth_bending")
                {
                    physics->SetClothBending(parsed);
                }
                else if (property == "cloth_damping")
                {
                    physics->SetClothDamping(parsed);
                }
                else
                {
                    physics->SetClothIterations(static_cast<uint32_t>(std::max(parsed, 1.0f)));
                }
                return true;
            }
            if (property == "cloth_wind_enabled")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid cloth boolean";
                    return false;
                }
                physics->SetClothWindEnabled(parsed);
                return true;
            }
            if (property == "cloth_pin_direction")
            {
                math::Vector3 parsed;
                if (!parse_vector3(value, parsed))
                {
                    error = "invalid cloth pin direction";
                    return false;
                }
                physics->SetClothPinDirection(parsed);
                return true;
            }
            if (property == "cloth_pin_mode")
            {
                const std::string name = to_lower_copy(value);
                for (uint32_t i = 0; i < static_cast<uint32_t>(ClothPinMode::Max); i++)
                {
                    if (name == cloth_pin_mode_names[i] || name == "\"" + std::string(cloth_pin_mode_names[i]) + "\"")
                    {
                        physics->SetClothPinMode(static_cast<ClothPinMode>(i));
                        return true;
                    }
                }
                error = "invalid cloth_pin_mode, expected edge, opposite_edges, border or none";
                return false;
            }

            error = "unsupported physics property";
            return false;
        }

        bool set_camera_property(Camera* camera, const std::string& property, const std::string& value, std::string& error)
        {
            if (property == "projection")
            {
                if (value == "perspective")
                {
                    camera->SetProjection(Projection_Perspective);
                    return true;
                }
                if (value == "orthographic")
                {
                    camera->SetProjection(Projection_Orthographic);
                    return true;
                }

                error = "invalid projection";
                return false;
            }
            if (property == "exposure_mode")
            {
                if (value == "manual")
                {
                    camera->SetExposureMode(CameraExposureMode::manual);
                    return true;
                }
                if (value == "automatic")
                {
                    camera->SetExposureMode(CameraExposureMode::automatic);
                    return true;
                }

                error = "invalid camera exposure mode";
                return false;
            }
            if (property == "controllable" || property == "flashlight")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid camera flag";
                    return false;
                }
                camera->SetFlag(property == "controllable" ? CameraFlags::CanBeControlled : CameraFlags::Flashlight, parsed);
                return true;
            }
            if (
                property == "fov_degrees" ||
                property == "aperture" ||
                property == "shutter_speed" ||
                property == "iso" ||
                property == "auto_exposure_adaptation_speed" ||
                property == "auto_exposure_compensation"
            )
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid camera float";
                    return false;
                }
                if (property == "fov_degrees")
                {
                    camera->SetFovHorizontalDeg(parsed);
                }
                else if (property == "aperture")
                {
                    camera->SetAperture(parsed);
                }
                else if (property == "shutter_speed")
                {
                    camera->SetShutterSpeed(parsed);
                }
                else if (property == "iso")
                {
                    camera->SetIso(parsed);
                }
                else if (property == "auto_exposure_adaptation_speed")
                {
                    camera->SetAutoExposureAdaptationSpeed(parsed);
                }
                else
                {
                    camera->SetAutoExposureCompensation(parsed);
                }
                return true;
            }

            error = "unsupported camera property";
            return false;
        }

        bool set_audio_source_property(AudioSource* audio_source, const std::string& property, const std::string& value, std::string& error)
        {
            if (property == "ambient_profile")
            {
                if (value != "0" && value != "1" && value != "2" && value != "3")
                { error = "ambient_profile must be 0 (region), 1 (cicadas), 2 (birds) or 3 (wind)"; return false; }
                audio_source->SetAmbientProfile(static_cast<uint32_t>(value[0] - '0'));
                return true;
            }
            if (property == "ambient")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed)) { error = "invalid ambient boolean"; return false; }
                audio_source->SetAmbient(parsed);
                return true;
            }
            if (property == "clip")
            {
                audio_source->SetAudioClip(value);
                return true;
            }
            if (property == "mute" || property == "play_on_start" || property == "loop" || property == "is_3d" || property == "reverb_enabled")
            {
                bool parsed = false;
                if (!parse_bool(value, parsed))
                {
                    error = "invalid audio boolean";
                    return false;
                }
                if (property == "mute")
                {
                    audio_source->SetMute(parsed);
                }
                else if (property == "play_on_start")
                {
                    audio_source->SetPlayOnStart(parsed);
                }
                else if (property == "loop")
                {
                    audio_source->SetLoop(parsed);
                }
                else if (property == "is_3d")
                {
                    audio_source->SetIs3d(parsed);
                }
                else
                {
                    audio_source->SetReverbEnabled(parsed);
                }
                return true;
            }
            if (property == "volume" || property == "pitch" || property == "reverb_room_size" || property == "reverb_decay" || property == "reverb_wet")
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid audio float";
                    return false;
                }
                if (property == "volume")
                {
                    audio_source->SetVolume(parsed);
                }
                else if (property == "pitch")
                {
                    audio_source->SetPitch(parsed);
                }
                else if (property == "reverb_room_size")
                {
                    audio_source->SetReverbRoomSize(parsed);
                }
                else if (property == "reverb_decay")
                {
                    audio_source->SetReverbDecay(parsed);
                }
                else
                {
                    audio_source->SetReverbWet(parsed);
                }
                return true;
            }

            error = "unsupported audio_source property";
            return false;
        }

        bool set_text_3d_property(
            Text3D* text_3d,
            const std::string& property,
            const std::string& value,
            std::string& error
        )
        {
            if (property == "text")
            {
                text_3d->SetText(value);
                return true;
            }

            if (property == "font_path")
            {
                if (!FileSystem::IsSupportedFontFile(value))
                {
                    error = "unsupported font file";
                    return false;
                }

                std::string resolved_path = value;
                if (!FileSystem::IsFile(resolved_path))
                {
                    resolved_path = ResourceCache::GetResourceDirectory(ResourceDirectory::Fonts) + "/" + value;
                }
                if (!FileSystem::IsFile(resolved_path))
                {
                    error = "font file not found";
                    return false;
                }

                text_3d->SetFontPath(resolved_path);
                return true;
            }

            if (property == "alignment")
            {
                const std::optional<Text3DAlignment> alignment = text_3d_alignment_from_name(value);
                if (!alignment)
                {
                    error = "invalid text_3d alignment";
                    return false;
                }

                text_3d->SetAlignment(*alignment);
                return true;
            }

            if (property == "resolution")
            {
                uint32_t resolution = 0;
                if (!parse_uint32(value, resolution))
                {
                    error = "invalid text_3d resolution";
                    return false;
                }

                text_3d->SetResolution(resolution);
                return true;
            }

            if (
                property == "size" ||
                property == "depth" ||
                property == "weight" ||
                property == "letter_spacing" ||
                property == "line_spacing"
            )
            {
                float parsed = 0.0f;
                if (!parse_float(value, parsed))
                {
                    error = "invalid text_3d float";
                    return false;
                }

                if (property == "size")
                {
                    text_3d->SetSize(parsed);
                }
                else if (property == "depth")
                {
                    text_3d->SetDepth(parsed);
                }
                else if (property == "weight")
                {
                    text_3d->SetWeight(parsed);
                }
                else if (property == "letter_spacing")
                {
                    text_3d->SetLetterSpacing(parsed);
                }
                else
                {
                    text_3d->SetLineSpacing(parsed);
                }

                return true;
            }

            error = "unsupported text_3d property";
            return false;
        }
    }

    bool assign_render_material(Render* render, const std::string& name_or_path, std::string& error)
    {
        if (name_or_path == "default")
        {
            render->SetDefaultMaterial();
            return true;
        }

        // prefer the cached resource so both resource names and paths bind
        if (std::shared_ptr<IResource> cached = get_resource_shared_by_name_or_path(name_or_path, ResourceType::Material))
        {
            render->SetMaterial(std::static_pointer_cast<Material>(cached));
            return true;
        }

        if (FileSystem::IsFile(name_or_path))
        {
            render->SetMaterial(name_or_path);
            return true;
        }

        error = "material not found by cached name, cached path, or file path: " + name_or_path;
        return false;
    }

    bool set_light_property(Light* light, const std::string& property, const std::string& value, std::string& error)
    {
        if (property == "light_type")
        {
            const std::optional<LightType> parsed = light_type_from_name(value);
            if (!parsed)
            {
                error = "invalid light_type";
                return false;
            }
            light->SetLightType(*parsed);
            return true;
        }
        if (property == "color")
        {
            Color parsed;
            if (!parse_color(value, parsed))
            {
                error = "invalid color";
                return false;
            }
            light->SetColor(parsed);
            return true;
        }
        if (property == "ies_profile")
        {
            light->SetIesProfile(value);
            if (!value.empty() && light->GetIesProfile() != value)
            {
                error = "ies profile could not be loaded, see console";
                return false;
            }
            return true;
        }
        if (property == "shadows" || property == "volumetric")
        {
            bool parsed = false;
            if (!parse_bool(value, parsed))
            {
                error = "invalid light flag";
                return false;
            }
            light->SetFlag(property == "shadows" ? LightFlags::Shadows : LightFlags::Volumetric, parsed);
            return true;
        }
        if (
            property == "temperature" || property == "intensity" || property == "range" ||
            property == "angle_degrees" || property == "area_width" || property == "area_height" ||
            property == "draw_distance" || property == "shadow_distance" || property == "volumetric_distance"
        )
        {
            float parsed = 0.0f;
            if (!parse_float(value, parsed))
            {
                error = "invalid light float";
                return false;
            }
            if (property == "temperature")
            {
                light->SetTemperature(parsed);
            }
            else if (property == "intensity")
            {
                light->SetIntensity(parsed);
            }
            else if (property == "range")
            {
                light->SetRange(parsed);
            }
            else if (property == "angle_degrees")
            {
                light->SetAngle(parsed * math::deg_to_rad);
            }
            else if (property == "area_width")
            {
                light->SetAreaWidth(parsed);
            }
            else if (property == "area_height")
            {
                light->SetAreaHeight(parsed);
            }
            else if (property == "draw_distance")
            {
                light->SetDrawDistance(parsed);
            }
            else if (property == "shadow_distance")
            {
                light->SetShadowDistance(parsed);
            }
            else
            {
                light->SetVolumetricDistance(parsed);
            }
            return true;
        }

        error = "unsupported light property";
        return false;
    }

    bool set_component_property(ComponentType type, Component* component, const std::string& property, const std::string& value, std::string& error)
    {
        bool changed = false;
        if (type == ComponentType::Render)
        {
            changed = set_render_property(static_cast<Render*>(component), property, value, error);
        }
        else if (type == ComponentType::Physics)
        {
            changed = set_physics_property(static_cast<Physics*>(component), property, value, error);
        }
        else if (type == ComponentType::Light)
        {
            changed = set_light_property(static_cast<Light*>(component), property, value, error);
        }
        else if (type == ComponentType::Camera)
        {
            changed = set_camera_property(static_cast<Camera*>(component), property, value, error);
        }
        else if (type == ComponentType::AudioSource)
        {
            changed = set_audio_source_property(static_cast<AudioSource*>(component), property, value, error);
        }
        else if (type == ComponentType::Text3D)
        {
            const std::string text_property =
                property.rfind("m_", 0) == 0
                ? property.substr(2)
                : property;
            changed = set_text_3d_property(static_cast<Text3D*>(component), text_property, value, error);
        }
        else if (type == ComponentType::Script && property == "file_path")
        {
            static_cast<Script*>(component)->LoadScriptFile(value);
            changed = true;
        }
        else
        {
            changed = set_component_member(component, property, value, error);
        }

        if (!changed && (error.empty() || error.rfind("unsupported", 0) == 0))
        {
            std::string member_error;
            changed = set_component_member(component, property, value, member_error);
            if (!changed)
            {
                error = member_error;
            }
        }

        return changed;
    }
}
