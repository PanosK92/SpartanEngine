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
#include "mcp_component_metadata.h"
#include "mcp_component_values.h"
#include "mcp_component_members.h"
#include "../world/components/audio_source.h"
#include "../world/components/camera.h"
#include "../world/components/car_service.h"
#include "../world/components/light.h"
#include "../world/components/particle_system.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/script.h"
#include "../world/components/spline.h"
#include "../world/components/terrain.h"
#include "../world/components/text3d.h"
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>
//==============================================

// what a component's properties are, their current values, ranges, enums and actions
namespace spartan::mcp_components
{
    using namespace mcp_common;

    namespace
    {
        std::string range_json(std::optional<float> min, std::optional<float> max)
        {
            std::string json = "{";
            bool first = true;
            if (min)
            {
                json += "\"min\":" + std::to_string(*min);
                first = false;
            }
            if (max)
            {
                if (!first)
                {
                    json += ",";
                }
                json += "\"max\":" + std::to_string(*max);
            }
            json += "}";
            return json;
        }

        std::string enum_values_json(std::initializer_list<std::pair<std::string, std::string>> values)
        {
            std::string json = "[";
            size_t index = 0;
            for (const std::pair<std::string, std::string>& value : values)
            {
                if (index != 0)
                {
                    json += ",";
                }
                json += "{\"name\":" + json_string(value.first) + ",\"value\":" + value.second + "}";
                index++;
            }
            json += "]";
            return json;
        }

        std::string projection_enum_values_json()
        {
            return enum_values_json({ { "perspective", json_string("perspective") }, { "orthographic", json_string("orthographic") } });
        }

        std::string camera_exposure_mode_enum_values_json()
        {
            return enum_values_json(
                {
                    { "manual", json_string("manual") },
                    { "automatic", json_string("automatic") }
                }
            );
        }

        std::string body_type_enum_values_json()
        {
            return enum_values_json({
                { "box", json_string("box") },
                { "sphere", json_string("sphere") },
                { "plane", json_string("plane") },
                { "capsule", json_string("capsule") },
                { "mesh", json_string("mesh") },
                { "mesh_convex", json_string("mesh_convex") },
                { "controller", json_string("controller") },
                { "vehicle", json_string("vehicle") },
                { "cloth", json_string("cloth") }
            });
        }

        std::string light_type_enum_values_json()
        {
            return enum_values_json({
                { "directional", json_string("directional") },
                { "point", json_string("point") },
                { "spot", json_string("spot") },
                { "area", json_string("area") }
            });
        }

        std::string spline_profile_enum_values_json()
        {
            return enum_values_json({
                { "road", json_string("road") },
                { "wall", json_string("wall") },
                { "tube", json_string("tube") },
                { "fence", json_string("fence") },
                { "channel", json_string("channel") }
            });
        }

        std::string spline_attach_mode_enum_values_json()
        {
            return enum_values_json({
                { "none", json_string("none") },
                { "centerline", json_string("centerline") },
                { "left_edge", json_string("left_edge") },
                { "right_edge", json_string("right_edge") },
                { "left_outer", json_string("left_outer") },
                { "right_outer", json_string("right_outer") }
            });
        }

        std::string spline_follow_mode_enum_values_json()
        {
            return enum_values_json({ { "clamp", "0" }, { "loop", "1" }, { "ping_pong", "2" } });
        }

        std::string text_3d_alignment_enum_values_json()
        {
            return enum_values_json({
                { "left", json_string("left") },
                { "center", json_string("center") },
                { "right", json_string("right") }
            });
        }

        std::string particle_preset_enum_values_json()
        {
            return enum_values_json({
                { "custom", "0" },
                { "fire", "1" },
                { "smoke", "2" },
                { "steam", "3" },
                { "sparks", "4" },
                { "dust", "5" },
                { "snow", "6" },
                { "rain", "7" },
                { "confetti", "8" },
                { "fireflies", "9" },
                { "blood", "10" },
                { "magic", "11" },
                { "explosion", "12" },
                { "waterfall", "13" },
                { "embers", "14" },
                { "tire_smoke", "15" },
                { "exhaust", "16" }
            });
        }

        std::string particle_blend_mode_enum_values_json()
        {
            return enum_values_json({ { "alpha", "0" }, { "premultiplied", "1" }, { "additive", "2" } });
        }

        std::string particle_lighting_mode_enum_values_json()
        {
            return enum_values_json({ { "lit", "0" }, { "unlit", "1" }, { "emissive", "2" } });
        }

        std::string particle_render_mode_enum_values_json()
        {
            return enum_values_json({ { "billboard", "0" }, { "volumetric", "1" }, { "leaf", "2" }, { "seed", "3" }, { "firefly", "4" }, { "leaf_litter", "5" }, { "vapor", "6" }, { "grass_clipping", "7" }, { "water_jet", "8" }, { "water_spray", "9" }, { "dirt_spray", "10" }, { "clod", "11" } });
        }
    }

    std::string component_types_json()
    {
        std::string json = "[";
        bool first = true;

        #define X(type, str) \
            if (!first) \
            { \
                json += ","; \
            } \
            first = false; \
            json += json_string(#str);
        SP_COMPONENT_LIST
        #undef X

        json += "]";
        return json;
    }

    std::string component_metadata_to_json(const ComponentMetadata& metadata)
    {
        std::string json = "{";
        json += "\"property\":" + json_string(metadata.property);
        if (!metadata.member.empty())
        {
            json += ",\"member\":" + json_string(metadata.member);
        }
        json += ",\"type\":" + json_string(metadata.type);
        json += ",\"writable\":" + json_bool(metadata.writable);
        if (!metadata.unit.empty())
        {
            json += ",\"unit\":" + json_string(metadata.unit);
        }
        if (!metadata.range.empty())
        {
            json += ",\"range\":" + metadata.range;
        }
        if (!metadata.enum_values.empty())
        {
            json += ",\"enum_values\":" + metadata.enum_values;
        }
        if (!metadata.side_effects.empty())
        {
            json += ",\"side_effects\":" + json_string_array(metadata.side_effects);
        }
        if (!metadata.read_only_reason.empty())
        {
            json += ",\"read_only_reason\":" + json_string(metadata.read_only_reason);
        }
        if (!metadata.recommended_default.empty())
        {
            json += ",\"recommended_default\":" + metadata.recommended_default;
        }
        if (!metadata.note.empty())
        {
            json += ",\"note\":" + json_string(metadata.note);
        }
        json += "}";
        return json;
    }

    void apply_common_member_metadata(ComponentMetadata& metadata)
    {
        const std::string property = metadata.property;
        if (property == "projection_type")
        {
            metadata.type = "enum";
            metadata.enum_values = projection_enum_values_json();
        }
        else if (property == "body_type")
        {
            metadata.type = "enum";
            metadata.enum_values = body_type_enum_values_json();
            metadata.side_effects.emplace_back("recreates physics body and shapes");
        }
        else if (property == "light_type")
        {
            metadata.type = "enum";
            metadata.enum_values = light_type_enum_values_json();
            metadata.side_effects.emplace_back("resets sensible range and shadow mode compatibility");
        }
        else if (property == "profile")
        {
            metadata.type = "enum";
            metadata.enum_values = spline_profile_enum_values_json();
            metadata.side_effects.emplace_back("changes generated spline cross section");
        }
        else if (property == "attach_mode")
        {
            metadata.type = "enum";
            metadata.enum_values = spline_attach_mode_enum_values_json();
            metadata.side_effects.emplace_back("changes how the spline samples its source spline");
        }
        else if (property == "follow_mode")
        {
            metadata.type = "enum";
            metadata.enum_values = spline_follow_mode_enum_values_json();
            metadata.side_effects.emplace_back("changes what happens when the follower reaches the end of the spline");
        }
        else if (property == "alignment")
        {
            metadata.type = "enum";
            metadata.enum_values = text_3d_alignment_enum_values_json();
            metadata.side_effects.emplace_back("regenerates 3d text geometry");
        }
        else if (property == "preset")
        {
            metadata.type = "enum";
            metadata.enum_values = particle_preset_enum_values_json();
            metadata.side_effects.emplace_back("overwrites multiple particle properties");
        }
        else if (property == "blend_mode")
        {
            metadata.type = "enum";
            metadata.enum_values = particle_blend_mode_enum_values_json();
            metadata.side_effects.emplace_back("changes particle material blending");
        }
        else if (property == "lighting_mode")
        {
            metadata.type = "enum";
            metadata.enum_values = particle_lighting_mode_enum_values_json();
            metadata.side_effects.emplace_back("changes particle lighting path");
        }
        else if (property == "render_mode")
        {
            metadata.type = "enum";
            metadata.enum_values = particle_render_mode_enum_values_json();
        }

        if (property.find("path") != std::string::npos || property.find("mesh") != std::string::npos || property.find("material") != std::string::npos)
        {
            if (metadata.unit.empty())
            {
                metadata.unit = "path or resource name";
            }
        }
        if (property.find("distance") != std::string::npos || property.find("width") != std::string::npos || property.find("height") != std::string::npos || property.find("radius") != std::string::npos || property.find("offset") != std::string::npos)
        {
            if (metadata.unit.empty())
            {
                metadata.unit = "meters";
            }
            if (metadata.range.empty())
            {
                metadata.range = range_json(0.0f, std::nullopt);
            }
        }
        if (property.find("angle") != std::string::npos || property.find("yaw") != std::string::npos)
        {
            if (metadata.unit.empty())
            {
                metadata.unit = "radians";
            }
        }
        if (property.find("fps") != std::string::npos)
        {
            metadata.unit = "frames per second";
            metadata.range = range_json(0.0f, std::nullopt);
        }
        if (property.find("rate") != std::string::npos)
        {
            metadata.unit = "per second";
            metadata.range = range_json(0.0f, std::nullopt);
        }
        if (property.find("count") != std::string::npos || property.find("resolution") != std::string::npos || property.find("segments") != std::string::npos || property.find("iterations") != std::string::npos)
        {
            metadata.range = range_json(0.0f, std::nullopt);
        }
        if (property.find("opacity") != std::string::npos || property.find("wet") != std::string::npos || property.find("blend") != std::string::npos || property.find("influence") != std::string::npos || property.find("stiffness") != std::string::npos || property.find("damping") != std::string::npos)
        {
            metadata.unit = "normalized";
            metadata.range = range_json(0.0f, 1.0f);
        }
        if (property == "mass")
        {
            metadata.unit = "kilograms";
            metadata.range = range_json(0.0f, std::nullopt);
            metadata.side_effects.emplace_back("updates rigid body mass");
        }
        if (property == "friction" || property == "friction_rolling" || property == "restitution")
        {
            metadata.unit = "coefficient";
            metadata.range = property == "restitution" ? range_json(0.0f, 1.0f) : range_json(0.0f, std::nullopt);
            metadata.side_effects.emplace_back("updates physics material");
        }
        if (property == "bounding_box" || property == "bounding_box_mesh" || property == "distance_squared" || property == "is_visible" || property == "lod_index" || property == "previous_lights" || property == "area_km2" || property == "height_samples" || property == "vertex_count" || property == "index_count" || property == "triangle_count")
        {
            metadata.note = "derived runtime state, edits can be overwritten by the component";
        }
        if (property == "spawn_burst")
        {
            metadata.side_effects.emplace_back("emits a particle burst");
        }
        if (property == "needs_road_regeneration")
        {
            metadata.note = "internal dirty flag, prefer component_action generate_road_mesh";
        }
        if (property == "source_spline_entity_id" || property == "instance_template_id" || property == "spline_entity_id")
        {
            metadata.unit = "entity id";
        }
        if (property == "progress")
        {
            metadata.unit = "normalized";
            metadata.range = range_json(0.0f, 1.0f);
        }
        if (property == "flip_forward")
        {
            metadata.note = "set true when the mesh drives backwards along the spline, rotates it 180 degrees";
        }
    }

    std::string component_properties_to_json(Component* component)
    {
        if (component == nullptr)
        {
            return "{}";
        }

        const ComponentType type = component->GetType();
        std::string json = "{";

        if (type == ComponentType::Render)
        {
            Render* render = static_cast<Render*>(component);
            json += "\"mesh\":" + json_string(render->GetMeshName());
            json += ",\"material\":" + json_string(render->GetMaterialName());
            json += ",\"default_material\":" + json_bool(render->IsUsingDefaultMaterial());
            json += ",\"visible\":" + json_bool(render->IsVisible());
            json += ",\"casts_shadows\":" + json_bool(render->HasFlag(RenderFlags::CastsShadows));
            json += ",\"exclude_from_ray_tracing\":" + json_bool(render->HasFlag(RenderFlags::ExcludeFromRayTracing));
            json += ",\"max_render_distance\":" + std::to_string(render->GetMaxRenderDistance());
            json += ",\"max_shadow_distance\":" + std::to_string(render->GetMaxShadowDistance());
        }
        else if (type == ComponentType::Physics)
        {
            Physics* physics = static_cast<Physics*>(component);
            json += "\"body_type\":" + json_string(body_type_to_name(physics->GetBodyType()));
            json += ",\"static\":" + json_bool(physics->IsStatic());
            json += ",\"kinematic\":" + json_bool(physics->IsKinematic());
            json += ",\"enabled\":" + json_bool(physics->IsEnabled());
            json += ",\"mass\":" + std::to_string(physics->GetMass());
            json += ",\"friction\":" + std::to_string(physics->GetFriction());
            json += ",\"friction_rolling\":" + std::to_string(physics->GetFrictionRolling());
            json += ",\"restitution\":" + std::to_string(physics->GetRestitution());
            json += ",\"center_of_mass\":" + json_vector3(physics->GetCenterOfMass());
            if (physics->GetBodyType() == BodyType::Cloth)
            {
                json += ",\"cloth_stiffness\":" + std::to_string(physics->GetClothStiffness());
                json += ",\"cloth_bending\":" + std::to_string(physics->GetClothBending());
                json += ",\"cloth_damping\":" + std::to_string(physics->GetClothDamping());
                json += ",\"cloth_iterations\":" + std::to_string(physics->GetClothIterations());
                json += ",\"cloth_wind_enabled\":" + json_bool(physics->GetClothWindEnabled());
                json += ",\"cloth_pin_direction\":" + json_vector3(physics->GetClothPinDirection());
                json += ",\"cloth_pin_mode\":" + json_string(cloth_pin_mode_names[static_cast<uint32_t>(physics->GetClothPinMode())]);
                json += ",\"cloth_released\":" + json_bool(physics->IsClothReleased());
            }
        }
        else if (type == ComponentType::Light)
        {
            Light* light = static_cast<Light*>(component);
            json += "\"light_type\":" + json_string(light_type_to_name(light->GetLightType()));
            json += ",\"color\":" + json_color(light->GetColor());
            json += ",\"temperature\":" + json_number(light->GetTemperature());
            json += ",\"intensity\":" + json_number(light->GetIntensityPhotometric());
            json += ",\"range\":" + json_number(light->GetRange());
            json += ",\"angle_degrees\":" + json_number(light->GetAngle() / math::deg_to_rad);
            json += ",\"area_width\":" + json_number(light->GetAreaWidth());
            json += ",\"area_height\":" + json_number(light->GetAreaHeight());
            json += ",\"shadows\":" + json_bool(light->GetFlag(LightFlags::Shadows));
            json += ",\"volumetric\":" + json_bool(light->GetFlag(LightFlags::Volumetric));
            json += ",\"draw_distance\":" + json_number(light->GetDrawDistance());
            json += ",\"shadow_distance\":" + json_number(light->GetShadowDistance());
            json += ",\"volumetric_distance\":" + json_number(light->GetVolumetricDistance());
            json += ",\"ies_profile\":" + json_string(light->GetIesProfile());
            if (light->GetIesSlot() != 0)
            {
                json += ",\"ies_lumens\":" + json_number(light->GetIesLumens());
                json += ",\"ies_peak_candela\":" + json_number(light->GetIesPeakCandela());
            }
        }
        else if (type == ComponentType::Camera)
        {
            Camera* camera = static_cast<Camera*>(component);
            json += "\"fov_degrees\":" + std::to_string(camera->GetFovHorizontalDeg());
            json += ",\"aperture\":" + std::to_string(camera->GetAperture());
            json += ",\"shutter_speed\":" + std::to_string(camera->GetShutterSpeed());
            json += ",\"iso\":" + std::to_string(camera->GetIso());
            json += ",\"exposure_mode\":" + json_string(
                camera->GetExposureMode() == CameraExposureMode::automatic ?
                "automatic" :
                "manual"
            );
            json += ",\"auto_exposure_adaptation_speed\":" +
                std::to_string(camera->GetAutoExposureAdaptationSpeed());
            json += ",\"auto_exposure_compensation\":" + std::to_string(camera->GetAutoExposureCompensation());
            json += ",\"projection\":" + json_string(camera->GetProjectionType() == Projection_Perspective ? "perspective" : "orthographic");
            json += ",\"controllable\":" + json_bool(camera->GetFlag(CameraFlags::CanBeControlled));
            json += ",\"flashlight\":" + json_bool(camera->GetFlag(CameraFlags::Flashlight));
        }
        else if (type == ComponentType::AudioSource)
        {
            AudioSource* audio_source = static_cast<AudioSource*>(component);
            json += "\"clip\":" + json_string(audio_source->GetAudioClipName());
            json += ",\"mute\":" + json_bool(audio_source->GetMute());
            json += ",\"play_on_start\":" + json_bool(audio_source->GetPlayOnStart());
            json += ",\"loop\":" + json_bool(audio_source->GetLoop());
            json += ",\"is_3d\":" + json_bool(audio_source->GetIs3d());
            json += ",\"ambient\":" + json_bool(audio_source->GetAmbient());
            json += ",\"ambient_gain\":" + std::to_string(audio_source->GetAmbientGain());
            json += ",\"ambient_profile\":" + std::to_string(audio_source->GetAmbientProfile());
            json += ",\"habitat_gain\":" + std::to_string(audio_source->GetHabitatGain());
            json += ",\"is_playing\":" + json_bool(audio_source->IsPlaying());
            json += ",\"volume\":" + std::to_string(audio_source->GetVolume());
            json += ",\"pitch\":" + std::to_string(audio_source->GetPitch());
            json += ",\"reverb_enabled\":" + json_bool(audio_source->GetReverbEnabled());
            json += ",\"reverb_room_size\":" + std::to_string(audio_source->GetReverbRoomSize());
            json += ",\"reverb_decay\":" + std::to_string(audio_source->GetReverbDecay());
            json += ",\"reverb_wet\":" + std::to_string(audio_source->GetReverbWet());
        }
        else if (type == ComponentType::Script)
        {
            Script* script = static_cast<Script*>(component);
            json += "\"file_path\":" + json_string(script->file_path);
        }
        else if (type == ComponentType::Text3D)
        {
            Text3D* text_3d = static_cast<Text3D*>(component);
            json += "\"text\":" + json_string(text_3d->GetText());
            json += ",\"font_path\":" + json_string(text_3d->GetFontPath());
            json += ",\"size\":" + json_number(text_3d->GetSize());
            json += ",\"depth\":" + json_number(text_3d->GetDepth());
            json += ",\"weight\":" + json_number(text_3d->GetWeight());
            json += ",\"letter_spacing\":" + json_number(text_3d->GetLetterSpacing());
            json += ",\"line_spacing\":" + json_number(text_3d->GetLineSpacing());
            json += ",\"resolution\":" + std::to_string(text_3d->GetResolution());
            json += ",\"alignment\":" + json_string(text_3d_alignment_to_name(text_3d->GetAlignment()));
            json += ",\"has_mesh\":" + json_bool(text_3d->HasMesh());
        }
        else
        {
            return component_member_properties_to_json(component);
        }

        json += "}";
        return json;
    }

    std::string editable_properties_json(ComponentType type)
    {
        if (type == ComponentType::Render)
        {
            return "[\"mesh\",\"material\",\"default_material\",\"visible\",\"casts_shadows\",\"exclude_from_ray_tracing\",\"max_render_distance\",\"max_shadow_distance\"]";
        }
        if (type == ComponentType::Physics)
        {
            return "[\"body_type\",\"static\",\"kinematic\",\"enabled\",\"mass\",\"friction\",\"friction_rolling\",\"restitution\",\"center_of_mass\",\"linear_velocity\",\"angular_velocity\",\"cloth_stiffness\",\"cloth_bending\",\"cloth_damping\",\"cloth_iterations\",\"cloth_wind_enabled\",\"cloth_pin_direction\",\"cloth_pin_mode\"]";
        }
        if (type == ComponentType::Light)
        {
            return "[\"light_type\",\"color\",\"temperature\",\"intensity\",\"range\",\"angle_degrees\",\"area_width\",\"area_height\",\"shadows\",\"volumetric\",\"draw_distance\",\"shadow_distance\",\"volumetric_distance\",\"ies_profile\"]";
        }
        if (type == ComponentType::Camera)
        {
            return
                "[\"fov_degrees\",\"aperture\",\"shutter_speed\",\"iso\","
                "\"exposure_mode\",\"auto_exposure_adaptation_speed\","
                "\"auto_exposure_compensation\",\"projection\","
                "\"controllable\",\"flashlight\"]";
        }
        if (type == ComponentType::AudioSource)
        {
            return "[\"clip\",\"mute\",\"play_on_start\",\"loop\",\"is_3d\",\"ambient\",\"ambient_profile\",\"volume\",\"pitch\",\"reverb_enabled\",\"reverb_room_size\",\"reverb_decay\",\"reverb_wet\"]";
        }
        if (type == ComponentType::Script)
        {
            return "[\"file_path\"]";
        }
        if (type == ComponentType::Text3D)
        {
            return "[\"text\",\"font_path\",\"size\",\"depth\",\"weight\",\"letter_spacing\",\"line_spacing\",\"resolution\",\"alignment\"]";
        }

        return "[]";
    }

    std::string component_actions_json(const ComponentType type)
    {
        if (type == ComponentType::Terrain)
        {
            return "[\"generate\"]";
        }
        if (type == ComponentType::Spline)
        {
            return "[\"generate_road_mesh\",\"clear_road_mesh\",\"spawn_instances\",\"clear_instances\",\"resample_control_points\",\"simplify_control_points\"]";
        }
        if (type == ComponentType::ParticleSystem)
        {
            return "[\"apply_preset\",\"trigger_burst\"]";
        }
        if (type == ComponentType::Physics)
        {
            return "[\"apply_force\",\"sync_wheel_offsets\",\"reset_tire_wear\",\"shift_up\",\"shift_down\",\"shift_to_neutral\",\"cloth_release\",\"cloth_reset\"]";
        }
        if (type == ComponentType::AudioSource)
        {
            return "[\"play\",\"stop\"]";
        }
        if (type == ComponentType::CarService)
        {
            return "[\"wash\"]";
        }
        if (type == ComponentType::Light)
        {
            return "[\"fit_to_mesh\"]";
        }
        if (type == ComponentType::Camera)
        {
            return "[\"focus_selected\"]";
        }
        if (type == ComponentType::Text3D)
        {
            return "[\"generate_mesh\",\"clear_mesh\"]";
        }

        return "[]";
    }

    std::string component_property_metadata_json(ComponentType type)
    {
        std::vector<ComponentMetadata> entries;
        const auto add = [&](ComponentMetadata metadata)
        {
            entries.emplace_back(std::move(metadata));
        };

        if (type == ComponentType::Render)
        {
            add({ "mesh", "", "string", true, "", "", "", { "loads or resolves render mesh", "updates render bounds and acceleration structure state" }, "", json_string("standard_cube") });
            add({ "material", "", "string", true, "", "", "", { "loads or resolves material resource", "changes rendered surface appearance" }, "", json_string("standard") });
            add({ "default_material", "", "bool", true, "", "", "", { "replaces the assigned material with the renderer default material" }, "", "false" });
            add({ "visible", "", "bool", true, "", "", "", {}, "", "true" });
            add({ "casts_shadows", "", "bool", true, "", "", "", { "affects shadow map participation" }, "", "true" });
            add({ "exclude_from_ray_tracing", "", "bool", true, "", "", "", { "affects blas and tlas participation" }, "", "false" });
            add({ "max_render_distance", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects distance culling" }, "", "0" });
            add({ "max_shadow_distance", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects shadow culling" }, "", "0" });
        }
        else if (type == ComponentType::Physics)
        {
            add({ "body_type", "", "enum", true, "", "", body_type_enum_values_json(), { "recreates physics body and shapes" }, "", json_string("box") });
            add({ "static", "", "bool", true, "", "", "", { "recreates or retags physics body" }, "", "false" });
            add({ "kinematic", "", "bool", true, "", "", "", { "changes simulation ownership of the body" }, "", "false" });
            add({ "enabled", "", "bool", true, "", "", "", { "enables or disables physics processing for the component" }, "", "true" });
            add({ "mass", "", "float", true, "kilograms", range_json(0.0f, std::nullopt), "", { "updates rigid body mass" }, "", "1" });
            add({ "friction", "", "float", true, "coefficient", range_json(0.0f, std::nullopt), "", { "updates physics material" }, "", "0.4" });
            add({ "friction_rolling", "", "float", true, "coefficient", range_json(0.0f, std::nullopt), "", { "updates rolling friction" }, "", "0.4" });
            add({ "restitution", "", "float", true, "coefficient", range_json(0.0f, 1.0f), "", { "updates physics material bounce" }, "", "0.2" });
            add({ "center_of_mass", "", "vector3", true, "meters local", "", "", { "changes rigid body center of mass" }, "", "[0,0,0]" });
            add({ "linear_velocity", "", "vector3", true, "meters per second", "", "", { "changes runtime rigid body velocity" }, "", "[0,0,0]" });
            add({ "angular_velocity", "", "vector3", true, "radians per second", "", "", { "changes runtime rigid body angular velocity" }, "", "[0,0,0]" });
            add({ "cloth_stiffness", "", "float", true, "normalized", range_json(0.0f, 1.0f), "", { "cloth only, resistance to stretching per solver iteration" }, "", "0.9" });
            add({ "cloth_bending", "", "float", true, "normalized", range_json(0.0f, 1.0f), "", { "cloth only, resistance to folding, silk low, canvas high" }, "", "0.3" });
            add({ "cloth_damping", "", "float", true, "normalized", range_json(0.0f, 1.0f), "", { "cloth only, velocity loss per sub-step" }, "", "0.01" });
            add({ "cloth_iterations", "", "int", true, "", range_json(1.0f, 32.0f), "", { "cloth only, solver passes per sub-step" }, "", "8" });
            add({ "cloth_wind_enabled", "", "bool", true, "", "", "", { "cloth only, the world wind blows the cloth, air drag applies either way" }, "", "true" });
            add({ "cloth_pin_direction", "", "vector3", true, "world direction", "", "", { "cloth only, vertices furthest along it are pinned and follow the entity, recreates the cloth" }, "", "[0,1,0]" });
            add({ "cloth_pin_mode", "", "enum", true, "", "", "[{\"name\":\"edge\",\"value\":\"edge\"},{\"name\":\"opposite_edges\",\"value\":\"opposite_edges\"},{\"name\":\"border\",\"value\":\"border\"},{\"name\":\"none\",\"value\":\"none\"}]", { "cloth only, edge is a flag, opposite_edges a hammock, border a trampoline, none drapes freely, recreates the cloth" }, "", json_string("edge") });
        }
        else if (type == ComponentType::Light)
        {
            add({ "light_type", "", "enum", true, "", "", light_type_enum_values_json(), { "resets sensible range and shadow mode compatibility" }, "", json_string("point") });
            add({ "color", "", "color", true, "linear rgba", range_json(0.0f, std::nullopt), "", { "updates light color and marks renderer lighting data dirty" }, "", "[1,1,1,1]" });
            add({ "temperature", "", "float", true, "kelvin", range_json(1000.0f, 40000.0f), "", { "updates light color from blackbody temperature" }, "", "6500" });
            add({ "intensity", "", "float", true, "lux for directional, lumens otherwise", range_json(0.0f, std::nullopt), "", { "updates photometric and radiometric light intensity" }, "point/spot 8500, area 12000, directional 120000 for visible blockouts", "8500" });
            add({ "range", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects light culling and shadow coverage" }, "point 30, spot 35, area 40", "30" });
            add({ "angle_degrees", "", "float", true, "degrees", range_json(0.1f, 179.0f), "", { "affects spot light cone and shadow projection" }, "", "45" });
            add({ "area_width", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects area light emitter size" }, "", "6" });
            add({ "area_height", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects area light emitter size" }, "", "3" });
            add({ "shadows", "", "bool", true, "", "", "", { "allocates and renders shadow maps when enabled" }, "", "true" });
            add({ "volumetric", "", "bool", true, "", "", "", { "enables volumetric lighting contribution" }, "", "false" });
            add({ "draw_distance", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects light icon and debug drawing visibility" }, "", "60" });
            add({ "shadow_distance", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects shadow rendering distance" }, "", "45" });
            add({ "volumetric_distance", "", "float", true, "meters", range_json(0.0f, std::nullopt), "", { "affects volumetric contribution distance" }, "", "0" });
            add({ "ies_profile", "", "string", true, "path relative to the project root", "", "", { "spot lights take the measured ies lm-63 distribution instead of the cone, angle becomes the profile extent, intensity stays lumens (ies_lumens is the file's flux)" }, "", json_string("") });
        }
        else if (type == ComponentType::Camera)
        {
            add({ "fov_degrees", "", "float", true, "degrees", range_json(1.0f, 179.0f), "", { "updates camera projection" }, "", "90" });
            add({ "aperture", "", "float", true, "f stop", range_json(0.01f, std::nullopt), "", { "changes manual exposure and depth of field behavior" }, "", "5.6" });
            add({ "shutter_speed", "", "float", true, "seconds", range_json(0.0001f, std::nullopt), "", { "changes manual exposure and motion blur behavior" }, "", "0.008" });
            add({ "iso", "", "float", true, "iso", range_json(1.0f, std::nullopt), "", { "changes manual exposure and film grain" }, "", "200" });
            add({
                "exposure_mode",
                "",
                "enum",
                true,
                "",
                "",
                camera_exposure_mode_enum_values_json(),
                { "selects physical or scene metered exposure" },
                "",
                json_string("automatic")
            });
            add({
                "auto_exposure_adaptation_speed",
                "",
                "float",
                true,
                "",
                range_json(0.0f, 10.0f),
                "",
                { "zero adapts immediately" },
                "",
                "1"
            });
            add({
                "auto_exposure_compensation",
                "",
                "float",
                true,
                "ev stops",
                range_json(-10.0f, 10.0f),
                "",
                { "positive values brighten automatic exposure" },
                "",
                "0"
            });
            add({ "projection", "", "enum", true, "", "", projection_enum_values_json(), { "updates camera projection" }, "", json_string("perspective") });
            add({ "controllable", "", "bool", true, "", "", "", { "enables editor fps camera controls" }, "", "true" });
            add({ "flashlight", "", "bool", true, "", "", "", { "creates or toggles transient camera flashlight entity" }, "", "false" });
        }
        else if (type == ComponentType::AudioSource)
        {
            add({ "clip", "", "string", true, "path or cached clip name", "", "", { "loads or resolves audio clip resource" }, "", json_string("") });
            add({ "mute", "", "bool", true, "", "", "", {}, "", "false" });
            add({ "play_on_start", "", "bool", true, "", "", "", { "changes behavior on component start" }, "", "false" });
            add({ "loop", "", "bool", true, "", "", "", { "changes playback looping behavior" }, "", "false" });
            add({ "is_3d", "", "bool", true, "", "", "", { "changes spatialization behavior" }, "", "true" });
            add({ "volume", "", "float", true, "linear gain", range_json(0.0f, 1.0f), "", { "updates playback gain" }, "", "1" });
            add({ "pitch", "", "float", true, "multiplier", range_json(0.0f, 4.0f), "", { "updates playback rate and pitch" }, "", "1" });
            add({ "reverb_enabled", "", "bool", true, "", "", "", { "enables reverb processing" }, "", "false" });
            add({ "reverb_room_size", "", "float", true, "normalized", range_json(0.0f, 1.0f), "", { "updates reverb parameters" }, "", "0.5" });
            add({ "reverb_decay", "", "float", true, "seconds", range_json(0.0f, std::nullopt), "", { "updates reverb parameters" }, "", "1" });
            add({ "reverb_wet", "", "float", true, "normalized", range_json(0.0f, 1.0f), "", { "updates reverb wet mix" }, "", "0.3" });
        }
        else if (type == ComponentType::Script)
        {
            add({ "file_path", "", "string", true, "path", "", "", { "changes script file loaded by the component" }, "", json_string("") });
        }
        else if (type == ComponentType::Text3D)
        {
            const std::vector<std::string> regeneration =
            {
                "marks generated mesh dirty",
                "regenerates geometry after a short debounce"
            };
            add({
                "text",
                "",
                "string",
                true,
                "utf 8",
                "",
                "",
                regeneration,
                "",
                json_string("Text")
            });
            add({
                "font_path",
                "",
                "string",
                true,
                "font resource path",
                "",
                "",
                regeneration,
                "",
                json_string("OpenSans/OpenSans-Medium.ttf")
            });
            add({
                "size",
                "",
                "float",
                true,
                "meters",
                range_json(0.01f, 1000.0f),
                "",
                regeneration,
                "",
                "1"
            });
            add({
                "depth",
                "",
                "float",
                true,
                "meters",
                range_json(0.001f, 1000.0f),
                "",
                regeneration,
                "",
                "0.1"
            });
            add({
                "weight",
                "",
                "float",
                true,
                "meters",
                range_json(0.0f, 1.0f),
                "",
                regeneration,
                "",
                "0"
            });
            add({
                "letter_spacing",
                "",
                "float",
                true,
                "meters",
                range_json(-10.0f, 100.0f),
                "",
                regeneration,
                "",
                "0"
            });
            add({
                "line_spacing",
                "",
                "float",
                true,
                "multiplier",
                range_json(0.1f, 10.0f),
                "",
                regeneration,
                "",
                "1.2"
            });
            add({
                "resolution",
                "",
                "uint32",
                true,
                "pixels per em",
                range_json(32.0f, 512.0f),
                "",
                regeneration,
                "",
                "128"
            });
            add({
                "alignment",
                "",
                "enum",
                true,
                "",
                "",
                text_3d_alignment_enum_values_json(),
                regeneration,
                "",
                json_string("left")
            });
            add({
                "has_mesh",
                "",
                "bool",
                false,
                "",
                "",
                "",
                {},
                "derived generated mesh state",
                "false"
            });
        }

        std::string json = "[";
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (i != 0)
            {
                json += ",";
            }
            json += component_metadata_to_json(entries[i]);
        }
        json += "]";
        return json;
    }
}
