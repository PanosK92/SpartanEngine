/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "mcp_texture_kernel.h"
#include "../core/progress_tracker.h"
#include "../file_system/file_system.h"
#include "../rendering/materials/material.h"
#include "../resource/import/image_importer.h"
#include "../resource/resource_cache.h"
#include "../rhi/texture.h"
#include "../world/world.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
//============================================

// materials, their presets and generated textures
namespace spartan::mcp_materials
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        std::optional<std::string> resolve_mcp_texture_path(const McpRequest& request, std::string& error)
        {
            const std::optional<std::string> path_arg = get_argument(request, "path");
            const std::optional<std::string> name_arg = get_argument(request, "name");
            if ((!path_arg || path_arg->empty()) && (!name_arg || name_arg->empty()))
            {
                error = "missing path or name";
                return std::nullopt;
            }

            const std::filesystem::path textures_directory =
                std::filesystem::path(World::GetGeneratedResourceDirectory()) / "textures";
            std::filesystem::path requested =
                path_arg && !path_arg->empty()
                ? std::filesystem::path(*path_arg)
                : std::filesystem::path(*name_arg);

            std::filesystem::path resolved;
            if (path_is_within(requested, textures_directory))
            {
                resolved = requested;
            }
            else
            {
                resolved = textures_directory / requested.filename();
            }

            if (to_lower_copy(resolved.extension().string()) != ".png")
            {
                resolved.replace_extension(".png");
            }
            resolved = std::filesystem::absolute(resolved).lexically_normal();
            if (!path_is_within(resolved, textures_directory))
            {
                error = "texture path must be inside cache/mcp/blockout/textures";
                return std::nullopt;
            }

            return FileSystem::GetRelativePath(resolved.generic_string());
        }

        std::string material_texture_type_to_name(MaterialTextureType type)
        {
            switch (type)
            {
            case MaterialTextureType::Color:
                return "color";
            case MaterialTextureType::Roughness:
                return "roughness";
            case MaterialTextureType::Metalness:
                return "metalness";
            case MaterialTextureType::Normal:
                return "normal";
            case MaterialTextureType::Occlusion:
                return "occlusion";
            case MaterialTextureType::Emission:
                return "emission";
            case MaterialTextureType::Height:
                return "height";
            case MaterialTextureType::AlphaMask:
                return "alpha_mask";
            case MaterialTextureType::Packed:
                return "packed";
            default:
                return "unknown";
            }
        }

        std::optional<MaterialTextureType> material_texture_type_from_name(const std::string& name)
        {
            if (name == "color" || name == "albedo" || name == "base_color")
            {
                return MaterialTextureType::Color;
            }
            if (name == "roughness")
            {
                return MaterialTextureType::Roughness;
            }
            if (name == "metalness" || name == "metallic")
            {
                return MaterialTextureType::Metalness;
            }
            if (name == "normal")
            {
                return MaterialTextureType::Normal;
            }
            if (name == "occlusion" || name == "ao")
            {
                return MaterialTextureType::Occlusion;
            }
            if (name == "emission" || name == "emissive")
            {
                return MaterialTextureType::Emission;
            }
            if (name == "height")
            {
                return MaterialTextureType::Height;
            }
            if (name == "alpha_mask" || name == "alpha")
            {
                return MaterialTextureType::AlphaMask;
            }
            if (name == "packed")
            {
                return MaterialTextureType::Packed;
            }

            return std::nullopt;
        }

        std::string material_property_to_name(MaterialProperty property)
        {
            switch (property)
            {
            case MaterialProperty::Gltf:
                return "gltf";
            case MaterialProperty::WorldHeight:
                return "world_space_height";
            case MaterialProperty::WorldWidth:
                return "world_space_width";
            case MaterialProperty::WorldSpaceUv:
                return "world_space_uv";
            case MaterialProperty::Tessellation:
                return "tessellation";
            case MaterialProperty::ColorR:
                return "color_r";
            case MaterialProperty::ColorG:
                return "color_g";
            case MaterialProperty::ColorB:
                return "color_b";
            case MaterialProperty::ColorA:
                return "color_a";
            case MaterialProperty::Roughness:
                return "roughness";
            case MaterialProperty::Metalness:
                return "metalness";
            case MaterialProperty::Normal:
                return "normal";
            case MaterialProperty::Height:
                return "height";
            case MaterialProperty::Clearcoat:
                return "clearcoat";
            case MaterialProperty::Clearcoat_Roughness:
                return "clearcoat_roughness";
            case MaterialProperty::Anisotropic:
                return "anisotropic";
            case MaterialProperty::AnisotropicRotation:
                return "anisotropic_rotation";
            case MaterialProperty::Sheen:
                return "sheen";
            case MaterialProperty::AlphaCutoff:
                return "alpha_cutoff";
            case MaterialProperty::AlphaBlend:
                return "alpha_blend";
            case MaterialProperty::SheenColorR:
                return "sheen_color_r";
            case MaterialProperty::SheenColorG:
                return "sheen_color_g";
            case MaterialProperty::SheenColorB:
                return "sheen_color_b";
            case MaterialProperty::SheenRoughness:
                return "sheen_roughness";
            case MaterialProperty::SubsurfaceScattering:
                return "subsurface_scattering";
            case MaterialProperty::SubsurfaceRadius:
                return "subsurface_radius";
            case MaterialProperty::SubsurfaceColorR:
                return "subsurface_color_r";
            case MaterialProperty::SubsurfaceColorG:
                return "subsurface_color_g";
            case MaterialProperty::SubsurfaceColorB:
                return "subsurface_color_b";
            case MaterialProperty::FlakeStrength:
                return "flake_strength";
            case MaterialProperty::FlakeScale:
                return "flake_scale";
            case MaterialProperty::PearlStrength:
                return "pearl_strength";
            case MaterialProperty::PearlColorR:
                return "pearl_color_r";
            case MaterialProperty::PearlColorG:
                return "pearl_color_g";
            case MaterialProperty::PearlColorB:
                return "pearl_color_b";
            case MaterialProperty::CoatTintR:
                return "coat_tint_r";
            case MaterialProperty::CoatTintG:
                return "coat_tint_g";
            case MaterialProperty::CoatTintB:
                return "coat_tint_b";
            case MaterialProperty::CoatTintStrength:
                return "coat_tint_strength";
            case MaterialProperty::Iridescence:
                return "iridescence";
            case MaterialProperty::IridescenceThickness:
                return "iridescence_thickness";
            case MaterialProperty::Ior:
                return "ior";
            case MaterialProperty::Absorption:
                return "absorption";
            case MaterialProperty::Thickness:
                return "thickness";
            case MaterialProperty::ThinWalled:
                return "thin_walled";
            case MaterialProperty::PaintPreset:
                return "paint_preset";
            case MaterialProperty::SurfacePreset:
                return "surface_preset";
            case MaterialProperty::NormalFromAlbedo:
                return "normal_from_albedo";
            case MaterialProperty::EmissiveFromAlbedo:
                return "emissive_from_albedo";
            case MaterialProperty::EmissiveColorR:
                return "emissive_color_r";
            case MaterialProperty::EmissiveColorG:
                return "emissive_color_g";
            case MaterialProperty::EmissiveColorB:
                return "emissive_color_b";
            case MaterialProperty::EmissiveIntensity:
                return "emissive_intensity";
            case MaterialProperty::TextureTilingX:
                return "texture_tiling_x";
            case MaterialProperty::TextureTilingY:
                return "texture_tiling_y";
            case MaterialProperty::TextureOffsetX:
                return "texture_offset_x";
            case MaterialProperty::TextureOffsetY:
                return "texture_offset_y";
            case MaterialProperty::TextureInvertX:
                return "texture_invert_x";
            case MaterialProperty::TextureInvertY:
                return "texture_invert_y";
            case MaterialProperty::TextureRotation:
                return "texture_rotation";
            case MaterialProperty::IsTerrain:
                return "texture_slope_based";
            case MaterialProperty::IsGrassBlade:
                return "is_grass_blade";
            case MaterialProperty::IsFoliage:
                return "is_foliage";
            case MaterialProperty::IsHair:
                return "is_hair";
            case MaterialProperty::IsFlower:
                return "is_flower";
            case MaterialProperty::WindAnimation:
                return "wind_animation";
            case MaterialProperty::ColorVariationFromInstance:
                return "color_variation_from_instance";
            case MaterialProperty::IsWater:
                return "vertex_animate_water";
            case MaterialProperty::MotionBlurRadial:
                return "motion_blur_radial";
            case MaterialProperty::IsSkidMark:
                return "is_skid_mark";
            case MaterialProperty::CullMode:
                return "cull_mode";
            default:
                return "unknown";
            }
        }

        std::optional<MaterialProperty> material_property_from_name(const std::string& name)
        {
            for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); i++)
            {
                const MaterialProperty property = static_cast<MaterialProperty>(i);
                if (name == material_property_to_name(property))
                {
                    return property;
                }
            }

            if (name == "world_height")
            {
                return MaterialProperty::WorldHeight;
            }
            if (name == "world_width")
            {
                return MaterialProperty::WorldWidth;
            }
            if (name == "world_uv")
            {
                return MaterialProperty::WorldSpaceUv;
            }
            if (name == "base_color_r")
            {
                return MaterialProperty::ColorR;
            }
            if (name == "base_color_g")
            {
                return MaterialProperty::ColorG;
            }
            if (name == "base_color_b")
            {
                return MaterialProperty::ColorB;
            }
            if (name == "base_color_a")
            {
                return MaterialProperty::ColorA;
            }
            if (name == "alpha" || name == "opacity")
            {
                return MaterialProperty::ColorA;
            }
            if (name == "metallic")
            {
                return MaterialProperty::Metalness;
            }
            if (name == "ior" || name == "refraction" || name == "refractive_index" || name == "index_of_refraction")
            {
                return MaterialProperty::Ior;
            }
            if (name == "glass_thickness" || name == "shell_thickness")
            {
                return MaterialProperty::Thickness;
            }
            if (name == "dye_density" || name == "tint_density")
            {
                return MaterialProperty::Absorption;
            }
            if (name == "subsurface")
            {
                return MaterialProperty::SubsurfaceScattering;
            }
            if (name == "emissive")
            {
                return MaterialProperty::EmissiveFromAlbedo;
            }

            return std::nullopt;
        }

        // gltf style names whose convention is inverted relative to the engine property
        std::optional<MaterialProperty> material_property_inverted_from_name(const std::string& name)
        {
            if (name == "transmission" || name == "transparency")
            {
                return MaterialProperty::ColorA;
            }

            return std::nullopt;
        }

        std::string material_property_names_csv()
        {
            std::string names;
            for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); i++)
            {
                const std::string name = material_property_to_name(static_cast<MaterialProperty>(i));
                if (name == "unknown")
                {
                    continue;
                }

                if (!names.empty())
                {
                    names += ", ";
                }
                names += name;
            }

            return names;
        }

        std::optional<MaterialPaintPreset> material_paint_preset_from_name(const std::string& name)
        {
            if (name == "gloss_solid")
            {
                return MaterialPaintPreset::GlossSolid;
            }
            if (name == "metallic")
            {
                return MaterialPaintPreset::Metallic;
            }
            if (name == "satin")
            {
                return MaterialPaintPreset::Satin;
            }
            if (name == "matte")
            {
                return MaterialPaintPreset::Matte;
            }
            if (name == "pearl")
            {
                return MaterialPaintPreset::Pearl;
            }
            if (name == "candy")
            {
                return MaterialPaintPreset::Candy;
            }
            if (name == "chameleon")
            {
                return MaterialPaintPreset::Chameleon;
            }

            return std::nullopt;
        }

        std::optional<MaterialSurfacePreset>
        material_surface_preset_from_name(const std::string& name)
        {
            if (name == "glass_clear")
            {
                return MaterialSurfacePreset::GlassClear;
            }
            if (name == "glass_tinted")
            {
                return MaterialSurfacePreset::GlassTinted;
            }
            if (name == "headlight_lens")
            {
                return MaterialSurfacePreset::HeadlightLens;
            }
            if (name == "taillight_lens")
            {
                return MaterialSurfacePreset::TaillightLens;
            }
            if (name == "rubber")
            {
                return MaterialSurfacePreset::RubberTire;
            }
            if (name == "carbon_fiber")
            {
                return MaterialSurfacePreset::CarbonFiber;
            }
            if (name == "chrome")
            {
                return MaterialSurfacePreset::Chrome;
            }
            if (name == "polished_metal")
            {
                return MaterialSurfacePreset::PolishedMetal;
            }
            if (name == "brake_disc")
            {
                return MaterialSurfacePreset::BrakeDisc;
            }
            if (name == "leather")
            {
                return MaterialSurfacePreset::Leather;
            }
            if (name == "black_plastic")
            {
                return MaterialSurfacePreset::BlackPlastic;
            }
            if (name == "emissive_red")
            {
                return MaterialSurfacePreset::EmissiveRedLight;
            }
            if (name == "emissive_white")
            {
                return MaterialSurfacePreset::EmissiveWhiteLight;
            }

            return std::nullopt;
        }

        std::string normalize_resource_key(const std::string& value)
        {
            std::string key = to_lower_copy(value);
            std::replace(key.begin(), key.end(), '\\', '/');
            while (key.rfind("./", 0) == 0)
            {
                key.erase(0, 2);
            }
            return key;
        }

        // a relative path the agent passed matches the absolute path the cache stores when it is its tail
        bool resource_path_matches(const std::string& stored, const std::string& wanted)
        {
            if (stored.empty() || wanted.empty())
            {
                return false;
            }
            if (stored == wanted)
            {
                return true;
            }
            const std::string& longer  = stored.size() > wanted.size() ? stored : wanted;
            const std::string& shorter = stored.size() > wanted.size() ? wanted : stored;
            return longer.size() > shorter.size() &&
                longer.compare(longer.size() - shorter.size(), shorter.size(), shorter) == 0 &&
                longer[longer.size() - shorter.size() - 1] == '/' && shorter.find('/') != std::string::npos;
        }

        IResource* get_resource_by_name_or_path(const std::string& name_or_path, ResourceType type)
        {
            const std::vector<std::shared_ptr<IResource>> resources = ResourceCache::GetResourcesSnapshot();
            for (const std::shared_ptr<IResource>& resource : resources)
            {
                if (!resource || (type != ResourceType::Max && resource->GetResourceType() != type))
                {
                    continue;
                }

                if (resource->GetObjectName() == name_or_path || resource->GetResourceFilePath() == name_or_path)
                {
                    return resource.get();
                }
            }

            // separators, case, relative vs absolute paths and a name given with its file extension, then the file
            // name alone when it is unique, the mcp server moves generated files into its library folder
            const std::string wanted      = normalize_resource_key(name_or_path);
            const std::string wanted_stem = normalize_resource_key(FileSystem::GetFileNameWithoutExtensionFromFilePath(name_or_path));
            IResource* name_match         = nullptr;
            uint32_t name_matches         = 0;
            for (const std::shared_ptr<IResource>& resource : resources)
            {
                if (!resource || (type != ResourceType::Max && resource->GetResourceType() != type))
                {
                    continue;
                }

                if (resource_path_matches(normalize_resource_key(resource->GetResourceFilePath()), wanted))
                {
                    return resource.get();
                }

                if (normalize_resource_key(resource->GetObjectName()) == wanted_stem)
                {
                    name_match = resource.get();
                    name_matches++;
                }
            }

            return name_matches == 1 ? name_match : nullptr;
        }

        Material* get_material_from_request(const McpRequest& request, std::string& error)
        {
            const std::optional<std::string> name = get_argument(request, "name");
            const std::optional<std::string> path = get_argument(request, "path");
            const std::string key = name ? *name : (path ? *path : "");
            if (key.empty())
            {
                error = "missing material name or path";
                return nullptr;
            }

            Material* material = static_cast<Material*>(get_resource_by_name_or_path(key, ResourceType::Material));

            // a material that exists on disk but is not used by anything yet is not in the cache
            if (material == nullptr && FileSystem::IsFile(key) && to_lower_copy(FileSystem::GetExtensionFromFilePath(key)) == EXTENSION_MATERIAL)
            {
                material = ResourceCache::Load<Material>(key).get();
            }

            if (material == nullptr)
            {
                error = "material not found, pass the name or the path material_create returned";
            }

            return material;
        }

        std::string material_to_json(Material* material)
        {
            if (material == nullptr)
            {
                return "null";
            }

            std::string json = "{";
            json += "\"resource\":" + resource_to_json(material);
            json += ",\"properties\":{";
            bool first_property = true;
            for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); i++)
            {
                const MaterialProperty property = static_cast<MaterialProperty>(i);
                const std::string name = material_property_to_name(property);
                if (name == "unknown")
                {
                    continue;
                }

                if (!first_property)
                {
                    json += ",";
                }
                first_property = false;
                const float value = material->GetProperty(property);
                json += json_string(name) + ":";
                json += std::isfinite(value)
                    ? std::to_string(value)
                    : "null";
            }
            json += "}";

            json += ",\"textures\":{";
            bool first_texture = true;
            for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialTextureType::Max); i++)
            {
                const MaterialTextureType texture_type = static_cast<MaterialTextureType>(i);
                if (!first_texture)
                {
                    json += ",";
                }
                first_texture = false;
                json += json_string(material_texture_type_to_name(texture_type)) + ":[";
                for (uint32_t slot = 0; slot < Material::slots_per_texture; slot++)
                {
                    if (slot != 0)
                    {
                        json += ",";
                    }
                    json += json_string(material->GetTexturePathByType(texture_type, static_cast<uint8_t>(slot)));
                }
                json += "]";
            }
            json += "}}";
            return json;
        }

        std::string command_material_get(const McpRequest& request)
        {
            std::string error;
            Material* material = get_material_from_request(request, error);
            if (material == nullptr)
            {
                return json_error(error);
            }

            return "{\"ok\":true,\"material\":" + material_to_json(material) + "}";
        }

        std::string command_material_set_property(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("material edits require edit mode");
            }

            std::string error;
            Material* material = get_material_from_request(request, error);
            if (material == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> property_arg = get_argument(request, "property");
            const std::optional<std::string> value_arg = get_argument(request, "value");
            if (!property_arg || !value_arg)
            {
                return json_error("missing property or value");
            }

            const std::string property_name = to_lower_copy(*property_arg);
            bool inverted = false;
            std::optional<MaterialProperty> property = material_property_from_name(property_name);
            if (!property)
            {
                property = material_property_inverted_from_name(property_name);
                inverted = property.has_value();
            }
            if (!property)
            {
                return json_error("invalid material property, valid names: " + material_property_names_csv());
            }

            float value = 0.0f;
            if (!parse_float(*value_arg, value))
            {
                return json_error("invalid material property value");
            }

            if (inverted)
            {
                value = std::clamp(1.0f - value, 0.0f, 1.0f);
            }

            if (*property == MaterialProperty::IsWater)
            {
                return json_error("a material cannot be made into water, use entity_create_water, it works for a fountain, a pool and the sea");
            }

            material->SetProperty(*property, value);
            std::string json = "{\"ok\":true,\"applied_property\":";
            json += json_string(material_property_to_name(*property));
            json += ",\"applied_value\":" + std::to_string(value);
            json += ",\"material\":" + material_to_json(material) + "}";
            return json;
        }

        std::string command_material_set_texture(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("material edits require edit mode");
            }

            std::string error;
            Material* material = get_material_from_request(request, error);
            if (material == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> texture_type_arg = get_argument(request, "texture_type");
            const std::optional<std::string> texture_path = get_argument(request, "texture_path");
            if (!texture_type_arg || !texture_path)
            {
                return json_error("missing texture_type or texture_path");
            }

            const std::optional<MaterialTextureType> texture_type = material_texture_type_from_name(to_lower_copy(*texture_type_arg));
            if (!texture_type)
            {
                return json_error("invalid material texture type");
            }

            uint8_t slot = 0;
            if (const std::optional<std::string> slot_arg = get_argument(request, "slot"))
            {
                uint32_t parsed = 0;
                if (!parse_uint32(*slot_arg, parsed) || parsed >= Material::slots_per_texture)
                {
                    return json_error("invalid texture slot");
                }
                slot = static_cast<uint8_t>(parsed);
            }

            material->SetTexture(*texture_type, *texture_path, slot);
            return "{\"ok\":true,\"material\":" + material_to_json(material) + "}";
        }

        std::string command_material_apply_preset(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("material edits require edit mode");
            }

            std::string error;
            Material* material = get_material_from_request(request, error);
            if (material == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> kind_arg = get_argument(request, "kind");
            const std::optional<std::string> preset_arg = get_argument(request, "preset");
            if (!kind_arg || !preset_arg)
            {
                return json_error("missing kind or preset");
            }

            const std::string kind = to_lower_copy(*kind_arg);
            const std::string preset = to_lower_copy(*preset_arg);
            if (kind == "paint")
            {
                const std::optional<MaterialPaintPreset> parsed = material_paint_preset_from_name(preset);
                if (!parsed)
                {
                    return json_error("invalid paint preset");
                }

                Color color(
                    material->GetProperty(MaterialProperty::ColorR),
                    material->GetProperty(MaterialProperty::ColorG),
                    material->GetProperty(MaterialProperty::ColorB),
                    material->GetProperty(MaterialProperty::ColorA)
                );
                if (const std::optional<std::string> color_arg = get_argument(request, "color"))
                {
                    if (!parse_color(*color_arg, color))
                    {
                        return json_error("invalid color");
                    }
                }
                material->ApplyPaintPreset(*parsed, color, true);
            }
            else if (kind == "surface")
            {
                const std::optional<MaterialSurfacePreset> parsed = material_surface_preset_from_name(preset);
                if (!parsed)
                {
                    return json_error("invalid surface preset");
                }
                material->ApplySurfacePreset(*parsed, true);
            }
            else
            {
                return json_error("kind must be paint or surface");
            }

            return "{\"ok\":true,\"material\":" + material_to_json(material) + "}";
        }

        std::string command_material_semantic_create(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("material creation requires edit mode");
            }

            const std::optional<std::string> path_arg = get_argument(request, "path");
            const std::optional<std::string> semantic_arg = get_argument(request, "semantic");
            if (!path_arg || path_arg->empty() || !semantic_arg)
            {
                return json_error("missing path or semantic");
            }

            std::string path_error;
            const std::optional<std::string> resolved_path =
                resolve_mcp_output_path(*path_arg, "materials", EXTENSION_MATERIAL, path_error);
            if (!resolved_path)
            {
                return json_error(path_error);
            }
            const std::string path = *resolved_path;
            std::filesystem::create_directories(std::filesystem::path(path).parent_path());
            const std::string semantic = to_lower_copy(*semantic_arg);
            std::shared_ptr<Material> material = ResourceCache::GetByPath<Material>(path);
            if (!material && FileSystem::IsFile(path))
            {
                material = ResourceCache::Load<Material>(path);
            }
            if (!material)
            {
                const std::filesystem::path file_path(path);
                if (file_path.has_parent_path())
                {
                    std::filesystem::create_directories(file_path.parent_path());
                }
                material = std::make_shared<Material>();
                material->SetResourceFilePath(path);
                material = ResourceCache::Cache(material);
            }
            if (!material)
            {
                return json_error("failed to create material");
            }

            Color color(0.8f, 0.8f, 0.8f, 1.0f);
            if (semantic == "painted_wall")
            {
                color = Color(0.72f, 0.68f, 0.58f, 1.0f);
            }
            else if (semantic == "wood")
            {
                color = Color(0.32f, 0.14f, 0.055f, 1.0f);
            }
            else if (semantic == "fabric")
            {
                color = Color(0.55f, 0.42f, 0.3f, 1.0f);
            }
            else if (semantic == "concrete")
            {
                color = Color(0.42f, 0.44f, 0.43f, 1.0f);
            }
            else if (semantic == "asphalt")
            {
                color = Color(0.035f, 0.04f, 0.045f, 1.0f);
            }
            else if (semantic == "masonry")
            {
                color = Color(0.4f, 0.28f, 0.2f, 1.0f);
            }
            else if (semantic == "rubber")
            {
                color = Color(0.018f, 0.02f, 0.022f, 1.0f);
            }
            else if (semantic == "road_paint")
            {
                color = Color(0.78f, 0.76f, 0.62f, 1.0f);
            }
            else if (semantic == "painted_metal")
            {
                color = Color(0.32f, 0.38f, 0.44f, 1.0f);
            }
            else if (semantic == "screen")
            {
                color = Color(0.005f, 0.008f, 0.012f, 1.0f);
            }
            else if (semantic == "screen_on")
            {
                color = Color(0.08f, 0.22f, 0.5f, 1.0f);
            }
            bool color_overridden = false;
            if (const std::optional<std::string> color_arg = get_argument(request, "color"))
            {
                if (!parse_color(*color_arg, color))
                {
                    return json_error("invalid color");
                }
                color_overridden = true;
            }

            if (semantic == "painted_wall" || semantic == "paint")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Matte, color, false);
            }
            else if (semantic == "wood")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Matte, color, false);
                material->SetProperty(MaterialProperty::Roughness, 0.72f);
                material->SetProperty(MaterialProperty::Sheen, 0.12f);
            }
            else if (
                semantic == "concrete" ||
                semantic == "asphalt" ||
                semantic == "masonry" ||
                semantic == "road_paint"
            )
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Matte, color, false);
                const float roughness =
                    semantic == "asphalt"
                    ? 0.92f
                    : semantic == "concrete"
                        ? 0.86f
                        : semantic == "masonry"
                            ? 0.82f
                            : 0.58f;
                material->SetProperty(MaterialProperty::Roughness, roughness);
            }
            else if (semantic == "rubber")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::RubberTire, false);
                material->SetColor(color);
            }
            else if (semantic == "painted_metal")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Satin, color, false);
                material->SetProperty(MaterialProperty::Metalness, 0.62f);
                material->SetProperty(MaterialProperty::Roughness, 0.38f);
            }
            else if (semantic == "black_plastic")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::BlackPlastic, false);
                if (color_overridden)
                {
                    material->SetColor(color);
                }
            }
            else if (semantic == "fabric")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Matte, color, false);
                material->SetProperty(MaterialProperty::Roughness, 0.88f);
                material->SetProperty(MaterialProperty::Sheen, 0.35f);
            }
            else if (semantic == "metal")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::PolishedMetal, false);
                material->SetColor(color);
            }
            else if (semantic == "chrome")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::Chrome, false);
                if (color_overridden)
                {
                    material->SetColor(color);
                }
            }
            else if (semantic == "glass")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::GlassClear, false);
                if (color_overridden)
                {
                    material->SetColor(color);
                }
            }
            else if (semantic == "screen")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::GlossSolid, color, false);
                material->SetProperty(MaterialProperty::Roughness, 0.18f);
            }
            else if (semantic == "screen_on")
            {
                material->ApplyPaintPreset(MaterialPaintPreset::GlossSolid, color, false);
                material->SetProperty(MaterialProperty::EmissiveFromAlbedo, 0.08f);
            }
            else if (semantic == "emissive")
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::EmissiveWhiteLight, false);
                material->SetColor(color);
            }
            else
            {
                return json_error("unsupported semantic material");
            }

            // the setters above already save, and an unchanged file is not written again, so its timestamp proves nothing
            material->SaveToFile(path);
            if (!FileSystem::IsFile(path))
            {
                return json_error("failed to save material");
            }

            return "{\"ok\":true,\"semantic\":" +
                json_string(semantic) + ",\"material\":" + material_to_json(material.get()) + "}";
        }

        std::string command_material_create(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("material creation requires edit mode");
            }

            const std::optional<std::string> path_arg = get_argument(request, "path");
            if (!path_arg || path_arg->empty())
            {
                return json_error("missing path");
            }
            std::string path_error;
            const std::optional<std::string> path =
                resolve_mcp_output_path(*path_arg, "materials", EXTENSION_MATERIAL, path_error);
            if (!path)
            {
                return json_error(path_error);
            }

            std::shared_ptr<Material> material = std::make_shared<Material>();
            const std::filesystem::path file_path(*path);
            if (file_path.has_parent_path())
            {
                std::filesystem::create_directories(file_path.parent_path());
            }
            material->SetResourceFilePath(*path);
            material->SaveToFile(*path);
            // caching a material whose file never landed hands back something that looks usable and then
            // resolves to nothing the next time the prefab is loaded
            if (!FileSystem::IsFile(*path))
            {
                return json_error("the material did not reach " + *path);
            }
            if (const std::optional<std::string> name = get_argument(request, "name"))
            {
                material->SetObjectName(*name);
            }

            material = ResourceCache::Cache(material);
            return "{\"ok\":true,\"material\":" + material_to_json(material.get()) + "}";
        }

        std::string command_texture_generate(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("texture generation requires edit mode");
            }

            std::string path_error;
            std::optional<std::string> path = resolve_mcp_texture_path(request, path_error);
            if (!path)
            {
                return json_error(path_error);
            }
            const std::string requested_path = *path;

            const std::optional<std::string> layers_arg = get_argument(request, "layers");
            if (!layers_arg || layers_arg->empty())
            {
                return json_error("layers are required");
            }

            mcp_texture_kernel::request settings;
            settings.font_directory = ResourceCache::GetResourceDirectory(ResourceDirectory::Fonts);

            // a value that will not parse is refused rather than left at the default, silently handing back
            // a 512 texture when 2048 was asked for produces an asset nobody ordered and no error to explain it
            std::string argument_error;
            auto read_uint = [&request, &argument_error](const char* key, uint32_t& target)
            {
                if (const std::optional<std::string> value = get_argument(request, key))
                {
                    uint32_t parsed = 0;
                    if (!parse_uint32(*value, parsed))
                    {
                        argument_error = std::string(key) + " must be a whole number";
                        return;
                    }
                    target = parsed;
                }
            };
            auto read_float = [&request, &argument_error](const char* key, float& target)
            {
                if (const std::optional<std::string> value = get_argument(request, key))
                {
                    float parsed = 0.0f;
                    if (!parse_float(*value, parsed))
                    {
                        argument_error = std::string(key) + " must be a number";
                        return;
                    }
                    target = parsed;
                }
            };

            read_uint("width", settings.width);
            read_uint("height", settings.height);
            read_uint("seed", settings.seed);
            read_float("normal_strength", settings.normal_strength);
            read_float("normal_bevel", settings.normal_bevel);
            read_float("base_roughness", settings.base_roughness);
            read_float("base_metalness", settings.base_metalness);
            if (!argument_error.empty())
            {
                return json_error(argument_error);
            }
            if (const std::optional<std::string> value = get_argument(request, "seamless"))
            {
                settings.seamless = to_lower_copy(*value) != "false";
            }

            std::string error;
            if (!mcp_texture_kernel::request_from_json(*layers_arg, settings, error))
            {
                return json_error(error);
            }

            bool contributes_surface = false;
            for (const mcp_texture_kernel::layer& entry : settings.layers)
            {
                contributes_surface =
                    contributes_surface ||
                    entry.roughness_value >= 0.0f || entry.metalness_value >= 0.0f || entry.occlusion > 0.0f;
            }

            mcp_texture_kernel::result generated;
            if (!mcp_texture_kernel::generate(settings, generated, error))
            {
                return json_error(error);
            }

            const std::filesystem::path color_path(*path);
            if (color_path.has_parent_path())
            {
                std::filesystem::create_directories(color_path.parent_path());
            }

            // the resource cache keeps serving a texture it already loaded from a path, so writing
            // over that file changes nothing on screen while the response still reports fresh stats,
            // the maps move to the next free suffix instead and the response carries the real path
            const std::string requested_stem = (color_path.parent_path() / color_path.stem()).generic_string();
            std::string stem = requested_stem;
            std::string written_path = *path;
            const auto any_map_cached = [](const std::string& candidate_stem)
            {
                for (
                    const char* suffix :
                    { ".png", "_normal.png", "_roughness.png", "_packed.png" }
                )
                {
                    if (ResourceCache::GetByPath<RHI_Texture>(candidate_stem + suffix))
                    {
                        return true;
                    }
                }
                return false;
            };
            bool relocated = false;
            for (uint32_t attempt = 2; any_map_cached(stem); attempt++)
            {
                stem = requested_stem + "_" + std::to_string(attempt);
                written_path = stem + ".png";
                relocated = true;
                if (attempt > 999)
                {
                    return json_error(
                        "every texture path derived from " + *path +
                        " is already loaded, pick a new name"
                    );
                }
            }
            path = written_path;
            const std::string normal_path    = stem + "_normal.png";
            const std::string roughness_path = stem + "_roughness.png";
            const std::string packed_path    = stem + "_packed.png";

            const bool write_normal = generated.stats.relief_range > 0.0001f;
            const bool write_packed = contributes_surface || write_normal;

            ImageImporter::SaveSdrRgba8(*path, generated.width, generated.height, generated.albedo.data());
            ImageImporter::SaveSdrRgba8(roughness_path, generated.width, generated.height, generated.roughness.data());
            if (write_normal)
            {
                ImageImporter::SaveSdrRgba8(normal_path, generated.width, generated.height, generated.normal.data());
            }
            if (write_packed)
            {
                ImageImporter::SaveSdrRgba8(packed_path, generated.width, generated.height, generated.packed.data());
            }

            if (!FileSystem::Exists(*path))
            {
                return json_error("texture could not be written to " + *path);
            }
            if (!FileSystem::Exists(roughness_path))
            {
                return json_error("roughness texture could not be written to " + roughness_path);
            }

            // wiring the maps here keeps the agent from creating a material and
            // forgetting to attach what it just generated
            std::string assigned_material;
            if (const std::optional<std::string> material_path = get_argument(request, "material_path"))
            {
                if (!material_path->empty())
                {
                    std::shared_ptr<Material> material = ResourceCache::GetByPath<Material>(*material_path);
                    if (!material && FileSystem::IsFile(*material_path))
                    {
                        material = ResourceCache::Load<Material>(*material_path);
                    }
                    if (!material)
                    {
                        return json_error("material_path could not be resolved: " + *material_path);
                    }

                    material->SetTexture(MaterialTextureType::Color, *path, 0);
                    material->SetTexture(MaterialTextureType::Roughness, roughness_path, 0);
                    if (write_normal)
                    {
                        material->SetTexture(MaterialTextureType::Normal, normal_path, 0);
                    }
                    if (write_packed)
                    {
                        material->SetTexture(MaterialTextureType::Packed, packed_path, 0);
                    }
                    assigned_material = *material_path;
                }
            }

            std::string json = "{\"ok\":true,\"path\":";
            json += json_string(*path);
            if (relocated)
            {
                json += ",\"requested_path\":" + json_string(requested_path);
                json += ",\"note\":\"requested path was already loaded, maps were written to a new name and the material rebound to it\"";
            }
            json += ",\"normal_path\":" + json_string(write_normal ? normal_path : "");
            json += ",\"roughness_path\":" + json_string(roughness_path);
            json += ",\"packed_path\":" + json_string(write_packed ? packed_path : "");
            json += ",\"material_path\":" + json_string(assigned_material);
            json += ",\"width\":" + std::to_string(generated.width);
            json += ",\"height\":" + std::to_string(generated.height);
            json += ",\"seamless\":" + json_bool(settings.seamless);
            json += ",\"layer_count\":" + std::to_string(settings.layers.size());
            json += ",\"stats\":{";
            json += "\"mean_color\":[" +
                std::to_string(generated.stats.mean_r) + "," +
                std::to_string(generated.stats.mean_g) + "," + std::to_string(generated.stats.mean_b) + "]";
            json += ",\"mean_luminance\":" + std::to_string(generated.stats.mean_luminance);
            json += ",\"contrast\":" + std::to_string(generated.stats.contrast);
            json += ",\"coverage\":" + std::to_string(generated.stats.coverage);
            json += ",\"seam_error\":" + std::to_string(generated.stats.seam_error);
            json += ",\"relief_range\":" + std::to_string(generated.stats.relief_range);
            json += "}}";
            return json;
        }
    }

    void Register()
    {
        RegisterMcpCommand("texture_generate", command_texture_generate);
        RegisterMcpCommand("material_get", command_material_get);
        RegisterMcpCommand("material_create", command_material_create);
        RegisterMcpCommand("material_set_property", command_material_set_property);
        RegisterMcpCommand("material_set_texture", command_material_set_texture);
        RegisterMcpCommand("material_apply_preset", command_material_apply_preset);
        RegisterMcpCommand("material_semantic_create", command_material_semantic_create);
    }
}
