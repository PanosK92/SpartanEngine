/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include <cctype>
#include <filesystem>
#include "material.h"
#include "../../resource/resource_cache.h"
#include "../../rhi/texture.h"
#include "../../rhi/device.h"
#include "../../world/world.h"
#include "../../geometry/generated_cache.h"
#include "../../core/progress_tracker.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//====================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        const char* material_property_to_char_ptr(MaterialProperty material_property)
        {
            switch (material_property)
            {
                // System / meta
                case MaterialProperty::Gltf:                       return "gltf";

                // World / geometry context
                case MaterialProperty::WorldHeight:                return "world_space_height";
                case MaterialProperty::WorldWidth:                 return "world_space_width";
                case MaterialProperty::WorldSpaceUv:               return "world_space_uv";
                case MaterialProperty::Tessellation:               return "tessellation";

                // Core PBR
                case MaterialProperty::ColorR:                     return "color_r";
                case MaterialProperty::ColorG:                     return "color_g";
                case MaterialProperty::ColorB:                     return "color_b";
                case MaterialProperty::ColorA:                     return "color_a";
                case MaterialProperty::Roughness:                  return "roughness";
                case MaterialProperty::Metalness:                  return "metalness";
                case MaterialProperty::Normal:                     return "normal";
                case MaterialProperty::Height:                     return "height";

                // Extended PBR
                case MaterialProperty::Clearcoat:                  return "clearcoat";
                case MaterialProperty::Clearcoat_Roughness:        return "clearcoat_roughness";
                case MaterialProperty::Anisotropic:                return "anisotropic";
                case MaterialProperty::AnisotropicRotation:        return "anisotropic_rotation";
                case MaterialProperty::Sheen:                      return "sheen";
                case MaterialProperty::SheenColorR:                return "sheen_color_r";
                case MaterialProperty::SheenColorG:                return "sheen_color_g";
                case MaterialProperty::SheenColorB:                return "sheen_color_b";
                case MaterialProperty::SheenRoughness:             return "sheen_roughness";
                case MaterialProperty::SubsurfaceScattering:       return "subsurface_scattering";
                case MaterialProperty::SubsurfaceRadius:           return "subsurface_radius";
                case MaterialProperty::SubsurfaceColorR:           return "subsurface_color_r";
                case MaterialProperty::SubsurfaceColorG:           return "subsurface_color_g";
                case MaterialProperty::SubsurfaceColorB:           return "subsurface_color_b";
                case MaterialProperty::FlakeStrength:              return "flake_strength";
                case MaterialProperty::FlakeScale:                 return "flake_scale";
                case MaterialProperty::PearlStrength:              return "pearl_strength";
                case MaterialProperty::PearlColorR:                return "pearl_color_r";
                case MaterialProperty::PearlColorG:                return "pearl_color_g";
                case MaterialProperty::PearlColorB:                return "pearl_color_b";
                case MaterialProperty::CoatTintR:                  return "coat_tint_r";
                case MaterialProperty::CoatTintG:                  return "coat_tint_g";
                case MaterialProperty::CoatTintB:                  return "coat_tint_b";
                case MaterialProperty::CoatTintStrength:           return "coat_tint_strength";
                case MaterialProperty::Iridescence:                return "iridescence";
                case MaterialProperty::IridescenceThickness:       return "iridescence_thickness";
                case MaterialProperty::Ior:                        return "ior";
                case MaterialProperty::Absorption:                 return "absorption";
                case MaterialProperty::Thickness:                  return "thickness";
                case MaterialProperty::ThinWalled:                 return "thin_walled";
                case MaterialProperty::PaintPreset:                return "paint_preset";
                case MaterialProperty::SurfacePreset:              return "surface_preset";
                case MaterialProperty::NormalFromAlbedo:           return "normal_from_albedo";
                case MaterialProperty::EmissiveFromAlbedo:         return "emissive_from_albedo";
                case MaterialProperty::EmissiveColorR:             return "emissive_color_r";
                case MaterialProperty::EmissiveColorG:             return "emissive_color_g";
                case MaterialProperty::EmissiveColorB:             return "emissive_color_b";
                case MaterialProperty::EmissiveIntensity:          return "emissive_intensity";
                case MaterialProperty::AlphaCutoff:                return "alpha_cutoff";
                case MaterialProperty::AlphaBlend:                 return "alpha_blend";

                // Texture transforms
                case MaterialProperty::TextureTilingX:             return "texture_tiling_x";
                case MaterialProperty::TextureTilingY:             return "texture_tiling_y";
                case MaterialProperty::TextureOffsetX:             return "texture_offset_x";
                case MaterialProperty::TextureOffsetY:             return "texture_offset_y";
                case MaterialProperty::TextureInvertX:             return "texture_invert_x";
                case MaterialProperty::TextureInvertY:             return "texture_invert_y";
                case MaterialProperty::TextureRotation:            return "texture_rotation";

                // Special effects
                case MaterialProperty::IsTerrain:                  return "texture_slope_based";
                case MaterialProperty::IsGrassBlade:               return "is_grass_blade";
                case MaterialProperty::IsFlower:                   return "is_flower";
                case MaterialProperty::IsFoliage:                   return "is_foliage";
                case MaterialProperty::IsHair:                      return "is_hair";
                case MaterialProperty::IsRoadSurface:               return "is_road_surface";
                case MaterialProperty::IsRoadPaint:                 return "is_road_paint";
                case MaterialProperty::IsGuardrail:                 return "is_guardrail";
                case MaterialProperty::IsRoadShoulder:              return "is_road_shoulder";
                case MaterialProperty::Retroreflection:             return "retroreflection";
                case MaterialProperty::RoadHalfWidth:               return "road_half_width";
                case MaterialProperty::WindAnimation:              return "wind_animation";
                case MaterialProperty::ColorVariationFromInstance: return "color_variation_from_instance";
                case MaterialProperty::IsRiver:                    return "is_river";
                case MaterialProperty::IsWater:                    return "vertex_animate_water";
                case MaterialProperty::MotionBlurRadial:           return "motion_blur_radial";
                case MaterialProperty::IsSkidMark:                 return "is_skid_mark";
                case MaterialProperty::TerrainBlend:               return "terrain_blend";
                case MaterialProperty::TerrainBlendSharpness:      return "terrain_blend_sharpness";
                case MaterialProperty::TerrainCoating:             return "terrain_coating";
                case MaterialProperty::TerrainCoatingScale:        return "terrain_coating_scale";

                // Render settings
                case MaterialProperty::CullMode:                   return "cull_mode";

                // Sentinel
                case MaterialProperty::Max:                        return "max";

                default:
                {
                    SP_ASSERT_MSG(false, "Unknown material property");
                    return nullptr;
                }
            }
        }

        // A world save goes through every material it uses. A file that already says the same is left alone,
        // the mesh dimensions are derived and depend on whatever used the material last.
        bool is_same_on_disk(const string& file_path, const pugi::xml_document& doc, const array<float, static_cast<uint32_t>(MaterialProperty::Max)>& defaults)
        {
            pugi::xml_document current;
            if (!current.load_file(file_path.c_str())) return false;
            const pugi::xml_node ours   = doc.child("Material");
            const pugi::xml_node theirs = current.child("Material");
            for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); ++i)
            {
                const MaterialProperty property = static_cast<MaterialProperty>(i);
                if (property == MaterialProperty::WorldWidth || property == MaterialProperty::WorldHeight) continue;
                const char* name          = material_property_to_char_ptr(property);
                const float value         = ours.child(name).text().as_float();
                const pugi::xml_node node = theirs.child(name);
                float saved = node ? node.text().as_float() : defaults[i];
                if (!node && property == MaterialProperty::ThinWalled)
                {
                    // what loading a file without it assumes
                    saved = theirs.child(material_property_to_char_ptr(MaterialProperty::Thickness)).text().as_float() < 0.05f ? 1.0f : 0.0f;
                }
                if (value != saved) return false;
            }
            const pugi::xml_node our_textures   = ours.child("textures");
            const pugi::xml_node their_textures = theirs.child("textures");
            for (pugi::xml_node texture : our_textures.children())
            {
                const pugi::xml_node other = their_textures.child(texture.name());
                // a packed texture is made from the others, one that was not needed this session is still good
                if (texture.attribute("texture_type").as_uint() == static_cast<uint32_t>(MaterialTextureType::Packed) &&
                    !*texture.attribute("texture_path").as_string()) continue;
                if (string_view(texture.attribute("texture_path").as_string()) != other.attribute("texture_path").as_string() ||
                    string_view(texture.attribute("texture_name").as_string()) != other.attribute("texture_name").as_string()) return false;
            }
            return true;
        }

        // per path mutex map, serializes concurrent saves so the tmp file and rename are not raced
        mutex& save_mutex_for(const string& file_path)
        {
            static mutex map_mutex;
            static unordered_map<string, unique_ptr<mutex>> mutexes;
            lock_guard<mutex> guard(map_mutex);
            auto it = mutexes.find(file_path);
            if (it == mutexes.end())
            {
                it = mutexes.emplace(file_path, make_unique<mutex>()).first;
            }
            return *it->second;
        }

        // the world saves the packed texture next to the material, a material saved by this version
        // records its path, older files are found by the naming the save used, duplicate material
        // names in one directory make that ambiguous so those keep packing from source
        string find_saved_packed_texture(const string& material_path, const string& recorded_path, const uint32_t slot)
        {
            if (!recorded_path.empty() && FileSystem::Exists(recorded_path))
            {
                return recorded_path;
            }

            const string directory = FileSystem::GetDirectoryFromFilePath(material_path);
            const string stem      = FileSystem::GetFileNameWithoutExtensionFromFilePath(material_path);
            if (directory.empty() || stem.empty())
            {
                return string();
            }

            if (FileSystem::Exists(directory + stem + "_2" + EXTENSION_MATERIAL))
            {
                return string();
            }

            const size_t underscore = stem.find_last_of('_');
            if (underscore != string::npos && underscore + 1 < stem.size())
            {
                const string suffix = stem.substr(underscore + 1);
                if (all_of(suffix.begin(), suffix.end(), [](unsigned char c) { return isdigit(c) != 0; }) &&
                    FileSystem::Exists(directory + stem.substr(0, underscore) + EXTENSION_MATERIAL))
                {
                    return string();
                }
            }

            // a world keeps its materials in materials/ and their packed textures in the sibling textures/
            vector<string> directories = { directory };
            const string materials_directory = "materials/";
            if (directory.size() >= materials_directory.size() && directory.compare(directory.size() - materials_directory.size(), materials_directory.size(), materials_directory) == 0)
            {
                directories.push_back(directory.substr(0, directory.size() - materials_directory.size()) + "textures/");
            }

            for (const string& texture_directory : directories)
            {
                const string base = texture_directory + stem + "_packed_slot" + to_string(slot);
                for (const string& candidate : { base + ".tex_packed" + EXTENSION_TEXTURE, base + EXTENSION_TEXTURE })
                {
                    if (FileSystem::Exists(candidate))
                    {
                        return candidate;
                    }
                }
            }

            return string();
        }
    }

    namespace texture_processing
    {
        // a source registered by path only holds no pixels, decode it now that a repack needs them
        void hydrate_source(RHI_Texture* texture)
        {
            if (!texture || texture->HasData() || texture->GetRhiResource())
            {
                return;
            }

            const string& path = texture->GetResourceFilePath();
            if (path.empty() || !FileSystem::IsSupportedImageFile(path) || !FileSystem::Exists(path))
            {
                return;
            }

            ResourceCache::EnsureTextureData(*texture);
        }

        // These arrays follow the shader's RGBA order, including when only one or two channels are stored.
        constexpr array<MaterialTextureType, 4> packed_types = {
            MaterialTextureType::Occlusion, MaterialTextureType::Roughness, MaterialTextureType::Metalness, MaterialTextureType::Height
        };
        constexpr array<uint32_t, 4> packed_flags = {
            RHI_Texture_PackedOcclusion, RHI_Texture_PackedRoughness, RHI_Texture_PackedMetalness, RHI_Texture_PackedHeight
        };
        constexpr uint32_t packed_flags_mask = RHI_Texture_Packed | RHI_Texture_PackedOcclusion | RHI_Texture_PackedRoughness |
                                               RHI_Texture_PackedMetalness | RHI_Texture_PackedHeight;

        struct PackedLayout
        {
            uint32_t flags = RHI_Texture_Packed;
            RHI_Format format = RHI_Format::BC3_Unorm;
            bool gltf = false;
            bool terrain = false;
            array<byte, 4> defaults = {};
        };

        PackedLayout packed_layout(const Material& material, uint8_t slot, const array<bool, 4>& present)
        {
            PackedLayout layout;
            layout.gltf    = material.GetProperty(MaterialProperty::Gltf) == 1.0f;
            layout.terrain = material.GetProperty(MaterialProperty::IsTerrain) != 0.0f;
            layout.defaults = {
                byte{255},
                static_cast<byte>(clamp(material.GetProperty(MaterialProperty::Roughness), 0.0f, 1.0f) * 255.0f),
                static_cast<byte>(clamp(material.GetProperty(MaterialProperty::Metalness), 0.0f, 1.0f) * 255.0f),
                byte{127}
            };

            uint32_t count = 0;
            for (size_t i = 0; i < present.size(); ++i)
            {
                if (!present[i]) continue;
                layout.flags |= packed_flags[i];
                ++count;
            }

            // Detail slots and terrain read default values directly. Only the main
            // material slot gates every channel by its presence in the material.
            if (slot == 0 && !layout.terrain)
            {
                if (count == 1) layout.format = RHI_Format::BC4_Unorm;
                if (count == 2) layout.format = RHI_Format::BC5_Unorm;
            }
            return layout;
        }

        bool is_mask_image(const string& path)
        {
            return FileSystem::IsSupportedImageFile(path) && !path.ends_with(".dds") && !path.ends_with(".DDS");
        }

        string packed_name(uint64_t key)
        {
            return "material_packed_" + to_string(key);
        }

        shared_ptr<RHI_Texture> find_packed(uint64_t key)
        {
            auto packed = ResourceCache::GetByName<RHI_Texture>(packed_name(key));
            if (packed && !packed->IsPersistent() && (packed->GetFlags() & RHI_Texture_Packed) &&
                packed->GetResourceState() == ResourceState::PreparedForGpu && packed->IsCompressedFormat())
                return packed;
            return nullptr;
        }

        shared_ptr<RHI_Texture> mask_placeholder(const string& path)
        {
            if (auto texture = ResourceCache::GetByPath<RHI_Texture>(path)) return texture;
            auto texture = make_shared<RHI_Texture>();
            texture->SetResourceFilePath(path);
            texture->SetFlags(RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream);
            return texture;
        }

        // A nonzero key on a miss tells PrepareForGpu to publish the final chain.
        // Both XML and programmatic materials use the same recipe and validation.
        shared_ptr<RHI_Texture> load_packed(const Material& material, uint8_t slot, const array<string, 4>& paths, uint64_t& pending_key)
        {
            pending_key = 0;
            if (!RHI_Device::Caps().bc_compression || all_of(paths.begin(), paths.end(), [](const string& p) { return p.empty(); }))
                return nullptr;

            generated_cache::Hash key;
            key.Add(uint32_t{3}); // packed layout and mip filtering
            array<bool, 4> present = {};
            for (size_t i = 0; i < paths.size(); ++i)
            {
                const string& path = paths[i];
                if (path.empty()) continue;
                if (!is_mask_image(path)) return nullptr;
                error_code ec;
                const uint64_t size = filesystem::file_size(path, ec);
                if (ec || !size) return nullptr;
                const auto time = filesystem::last_write_time(path, ec);
                if (ec) return nullptr;

                present[i] = true;
                string norm = filesystem::path(path).lexically_normal().generic_string();
                transform(norm.begin(), norm.end(), norm.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
                key.Add(norm);
                key.Add(size);
                key.Add(static_cast<int64_t>(time.time_since_epoch().count()));
            }
            const PackedLayout layout = packed_layout(material, slot, present);
            key.Add(layout.flags);
            key.Add(layout.format);
            key.Add(layout.gltf);
            key.Add(layout.terrain);
            if (layout.format == RHI_Format::BC3_Unorm)
            {
                // Only absent channels bake the material's scalar defaults.
                if (!present[1]) key.Add(layout.defaults[1]);
                if (!present[2]) key.Add(layout.defaults[2]);
            }

            if (auto existing = find_packed(key.value)) return existing;

            const auto path = generated_cache::Path(World::GetResourceDirectory(), "packed_textures", key.value);
            array<uint32_t, 5> meta;
            vector<RHI_Texture_Slice> slices;
            if (!RHI_Texture::LoadCachedMips(path, key.value, meta, slices) ||
                meta[2] != static_cast<uint32_t>(layout.format) || meta[3] != layout.flags)
            {
                pending_key = key.value;
                return nullptr;
            }

            const string name = packed_name(key.value);
            auto packed = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D, meta[0], meta[1], 1, meta[4], layout.format,
                RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream | RHI_Texture_PackedCache | meta[3], name.c_str(), std::move(slices)
            );
            packed->SetPersistent(false);
            packed->SetCompressionFormat(layout.format);
            if (packed->GetResourceState() != ResourceState::PreparedForGpu) return packed;
            return ResourceCache::Cache(packed);
        }

        // a scanned height map rarely uses more than a slice of its range, stretch it between its 0.5 and 99.5
        // percentiles so one unit of height means the same relief on every map, only the red channel is read
        void stretch_height_range(vector<byte>& height)
        {
            array<size_t, 256> histogram = {};
            for (size_t i = 0; i < height.size(); i += 4)
            {
                histogram[to_integer<uint8_t>(height[i])]++;
            }

            const size_t tail = max<size_t>((height.size() / 4) / 200, 1);
            int low           = 0;
            int high          = 255;
            for (size_t seen = 0; low < 255; low++)
            {
                seen += histogram[low];
                if (seen > tail)
                {
                    break;
                }
            }
            for (size_t seen = 0; high > 0; high--)
            {
                seen += histogram[high];
                if (seen > tail)
                {
                    break;
                }
            }

            // already wide, or flat enough that a stretch would only blow up noise
            if (high - low < 4 || high - low > 240)
            {
                return;
            }

            const float scale = 255.0f / static_cast<float>(high - low);
            for (size_t i = 0; i < height.size(); i += 4)
            {
                const float value = (static_cast<float>(to_integer<uint8_t>(height[i])) - static_cast<float>(low)) * scale;
                height[i]         = static_cast<byte>(clamp(value, 0.0f, 255.0f));
            }
        }

        void merge_alpha_mask_into_color_alpha(vector<byte>& albedo, vector<byte>& mask)
        {
            SP_ASSERT_MSG(albedo.size() == mask.size(), "The dimensions must be equal");

            for (size_t i = 0; i < albedo.size(); i += 4)
            {
                float alpha_albedo   = static_cast<float>(albedo[i + 3]) / 255.0f; // channel a
                float alpha_mask     = static_cast<float>(mask[i]) / 255.0f;       // channel r
                float alpha_combined = min(alpha_albedo, alpha_mask);

                albedo[i + 3] = static_cast<byte>(alpha_combined * 255.0f);
            }
        }

        void generate_normal_from_albedo(const vector<byte>& albedo_data, vector<byte>& normal_data, uint32_t width, uint32_t height, bool flip_y = true, float intensity = 4.0f)
        {
            // validate inputs
            SP_ASSERT_MSG(albedo_data.size() == width * height * 4, "Invalid albedo data size");
            SP_ASSERT_MSG(intensity > 0.0f, "Intensity must be positive");
            normal_data.resize(width * height * 4);

            // 5x5 sobel kernels for x and y gradients
            const int sobel_x[5][5] =
            {
                {-2, -1,  0,  1,  2},
                {-3, -2,  0,  2,  3},
                {-4, -3,  0,  3,  4},
                {-3, -2,  0,  2,  3},
                {-2, -1,  0,  1,  2}
            };
            const int sobel_y[5][5] =
            {
                {-2, -3, -4, -3, -2},
                {-1, -2, -3, -2, -1},
                { 0,  0,  0,  0,  0},
                { 1,  2,  3,  2,  1},
                { 2,  3,  4,  3,  2}
            };

            // function to get perceptual luminance (grayscale)
            auto get_grayscale = [&](uint32_t px, uint32_t py) -> float
            {
                uint32_t index = (py * width + px) * 4;
                float r = static_cast<float>(to_integer<uint8_t>(albedo_data[index + 0])) / 255.0f;
                float g = static_cast<float>(to_integer<uint8_t>(albedo_data[index + 1])) / 255.0f;
                float b = static_cast<float>(to_integer<uint8_t>(albedo_data[index + 2])) / 255.0f;
                // perceptual luminance (itu-r bt.709)
                return 0.2126f * r + 0.7152f * g + 0.0722f * b;
            };

            // temporary buffer for normal map before post-processing
            vector<Vector3> temp_normals(width * height);

            // compute gradients and normals
            for (uint32_t y = 0; y < height; ++y)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    float gx = 0.0f, gy = 0.0f;

                    // apply 5x5 sobel kernels
                    for (int j = -2; j <= 2; ++j)
                    {
                        for (int i = -2; i <= 2; ++i)
                        {
                            int px = (x + i + width) % width;
                            int py = (y + j + height) % height;
                            float value = get_grayscale(px, py);
                            gx += value * sobel_x[j + 2][i + 2];
                            gy += value * sobel_y[j + 2][i + 2];
                        }
                    }

                    // normalize gradient magnitude and apply intensity
                    float scale = 1.0f / 128.0f;
                    gx *= scale * intensity;
                    gy *= scale * intensity;

                    // compute normal (z = 1 for surface facing up)
                    Vector3 normal(gx, flip_y ? -gy : gy, 1.0f);
                    normal.Normalize();

                    // store in temporary buffer
                    temp_normals[y * width + x] = normal;
                }
            }

            // 3x3 gaussian kernel for smoothing
            const float gaussian[3][3] =
            {
                {1.0f / 16.0f, 2.0f / 16.0f, 1.0f / 16.0f},
                {2.0f / 16.0f, 4.0f / 16.0f, 2.0f / 16.0f},
                {1.0f / 16.0f, 2.0f / 16.0f, 1.0f / 16.0f}
            };

            // apply gaussian blur and store final normals
            for (uint32_t y = 0; y < height; ++y)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    Vector3 blurred_normal(0.0f, 0.0f, 0.0f);

                    // apply gaussian blur
                    for (int j = -1; j <= 1; ++j)
                    {
                        for (int i = -1; i <= 1; ++i)
                        {
                            int px = (x + i + width) % width;
                            int py = (y + j + height) % height;
                            Vector3 n = temp_normals[py * width + px];
                            float weight = gaussian[j + 1][i + 1];
                            blurred_normal.x += n.x * weight;
                            blurred_normal.y += n.y * weight;
                            blurred_normal.z += n.z * weight;
                        }
                    }

                    // re-normalize after blurring
                    blurred_normal.Normalize();

                    // map to [0,1] for storage
                    blurred_normal = (blurred_normal + Vector3::One) * 0.5f;

                    // store in output
                    uint32_t index = (y * width + x) * 4;
                    normal_data[index + 0] = static_cast<byte>(static_cast<uint8_t>(blurred_normal.x * 255.0f)); // r: x direction
                    normal_data[index + 1] = static_cast<byte>(static_cast<uint8_t>(blurred_normal.y * 255.0f)); // g: y direction
                    normal_data[index + 2] = static_cast<byte>(static_cast<uint8_t>(blurred_normal.z * 255.0f)); // b: z direction
                    normal_data[index + 3] = static_cast<byte>(255); // a: full opacity
                }
            }
        }

        void resize_texture(const vector<byte>& src_data, uint32_t src_width, uint32_t src_height, uint32_t src_channels, vector<byte>& dst_data, uint32_t dst_width, uint32_t dst_height)
        {
            SP_ASSERT_MSG(src_channels >= 1 && src_channels <= 4, "Invalid channel count");
            SP_ASSERT_MSG(src_data.size() == src_width * src_height * src_channels, "Invalid source data size");
            dst_data.resize(dst_width * dst_height * 4);

            auto get_pixel = [&](uint32_t x, uint32_t y) -> Vector4
            {
                x = clamp(x, 0u, src_width - 1);
                y = clamp(y, 0u, src_height - 1);
                uint32_t index = (y * src_width + x) * src_channels;

                // handle different channel counts - expand to RGBA
                float r = static_cast<float>(src_data[index + 0]) / 255.0f;
                float g = (src_channels >= 2) ? static_cast<float>(src_data[index + 1]) / 255.0f : r;
                float b = (src_channels >= 3) ? static_cast<float>(src_data[index + 2]) / 255.0f : r;
                float a = (src_channels >= 4) ? static_cast<float>(src_data[index + 3]) / 255.0f : 1.0f;

                return Vector4(r, g, b, a);
            };

            for (uint32_t y = 0; y < dst_height; ++y)
            {
                for (uint32_t x = 0; x < dst_width; ++x)
                {
                    // bilinear interpolation
                    float src_x = static_cast<float>(x) * src_width / dst_width;
                    float src_y = static_cast<float>(y) * src_height / dst_height;

                    uint32_t x0 = static_cast<uint32_t>(src_x);
                    uint32_t y0 = static_cast<uint32_t>(src_y);
                    float fx    = src_x - x0;
                    float fy    = src_y - y0;

                    Vector4 p00 = get_pixel(x0, y0);
                    Vector4 p10 = get_pixel(x0 + 1, y0);
                    Vector4 p01 = get_pixel(x0, y0 + 1);
                    Vector4 p11 = get_pixel(x0 + 1, y0 + 1);

                    Vector4 interpolated = Vector4::Lerp(Vector4::Lerp(p00, p10, fx), Vector4::Lerp(p01, p11, fx), fy);
                    uint32_t index       = (y * dst_width + x) * 4;
                    dst_data[index + 0]  = static_cast<byte>(interpolated.x * 255.0f);
                    dst_data[index + 1]  = static_cast<byte>(interpolated.y * 255.0f);
                    dst_data[index + 2]  = static_cast<byte>(interpolated.z * 255.0f);
                    dst_data[index + 3]  = static_cast<byte>(interpolated.w * 255.0f);
                }
            }
        }

        void pack_masks(Material* material, uint8_t slot, uint64_t& pending_key)
        {
            auto* previous = material->GetTexture(MaterialTextureType::Packed, slot);
            if (material->IsPackedFromDisk(slot) && previous && previous->IsCompressedFormat() && previous->HasData())
                return;

            // XML loading and GPU preparation run in separate phases. Another
            // material may have finished this exact recipe between the two.
            if (pending_key)
            {
                if (auto shared = find_packed(pending_key))
                {
                    material->SetTexture(MaterialTextureType::Packed, shared.get(), slot, false);
                    pending_key = 0;
                    return;
                }
            }

            array<RHI_Texture*, 4> sources = {};
            array<bool, 4> present = {};
            array<shared_ptr<RHI_Texture>, 4> decoded;
            uint32_t width = 1, height = 1;
            bool recoverable = true;
            for (size_t i = 0; i < sources.size(); ++i)
            {
                RHI_Texture*& source = sources[i];
                source = material->GetTexture(packed_types[i], slot);
                if (!source) continue;
                present[i] = true;
                hydrate_source(source);
                const string& path = source->GetResourceFilePath();
                const bool from_image = pending_key || (is_mask_image(path) && FileSystem::Exists(path));
                recoverable &= from_image;

                // A different material can already be sampling this path as color.
                // Read its original channels without mutating the shared GPU texture.
                if (source->IsCompressedFormat() && from_image)
                {
                    decoded[i] = make_shared<RHI_Texture>();
                    decoded[i]->SetFlags(RHI_Texture_Srv | RHI_Texture_DeferUpload);
                    if (decoded[i]->LoadFromFile(path)) source = decoded[i].get();
                }
                const auto* mip = source->GetMip(0, 0);
                const size_t pixels = static_cast<size_t>(source->GetWidth()) * source->GetHeight();
                const uint32_t channels = source->GetChannelCount();
                if (!mip || !pixels || source->IsCompressedFormat() || channels < 1 || channels > 4 || mip->bytes.size() != pixels * channels)
                {
                    source = nullptr;
                    pending_key = 0; // never cache a temporary default over a failed source
                    recoverable = false;
                    continue;
                }
                // Color resolution must not affect mask size, even on a cold load.
                width  = max(width, source->GetWidth());
                height = max(height, source->GetHeight());
            }

            const PackedLayout layout = packed_layout(*material, slot, present);
            if (layout.flags == RHI_Texture_Packed)
            {
                material->SetTexture(MaterialTextureType::Packed, nullptr, slot, false);
                return;
            }

            const string name = pending_key ? packed_name(pending_key) : material->GetObjectName() + "_packed_slot" + to_string(slot);
            const uint32_t cache_flag = pending_key && !World::GetResourceDirectory().empty() ? RHI_Texture_PackedCache : 0u;
            auto packed = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R8G8B8A8_Unorm,
                RHI_Texture_Srv | RHI_Texture_Compress | cache_flag | layout.flags, name.c_str()
            );
            packed->SetPersistent(material->IsPersistent() && !recoverable);
            packed->SetCompressionFormat(layout.format);
            packed->AllocateMip();
            auto& output = packed->GetMip(0, 0)->bytes;

            // Read matching RGBA sources in place. At most one resized or
            // stretched image is live, and absent masks need no scratch buffer.
            vector<byte> scratch;
            for (size_t i = 0; i < sources.size(); ++i)
            {
                auto* source = sources[i];
                if (!source)
                {
                    for (size_t j = i; j < output.size(); j += 4)
                        output[j] = layout.defaults[i];
                    continue;
                }
                const auto* data = &source->GetMip(0, 0)->bytes;
                if (source->GetWidth() != width || source->GetHeight() != height || source->GetChannelCount() != 4)
                {
                    resize_texture(*data, source->GetWidth(), source->GetHeight(), source->GetChannelCount(), scratch, width, height);
                    data = &scratch;
                }
                if (i == 3 && layout.terrain)
                {
                    if (data != &scratch) scratch = *data;
                    stretch_height_range(scratch);
                    data = &scratch;
                }

                // glTF uses green for roughness and blue for metalness.
                const size_t component = layout.gltf && (i == 1 || i == 2) ? i : 0;
                for (size_t j = 0; j < output.size(); j += 4)
                    output[j + i] = (*data)[j + component];
            }

            // A procedural fallback stays material-owned until World chooses its
            // unique file. Claiming a path early could reuse a stale native map.
            material->SetTexture(MaterialTextureType::Packed, packed.get(), slot, false);
        }

        void pack_textures(Material* material, const uint8_t slot, uint64_t& pending_key)
        {
            RHI_Texture* texture_color      = material->GetTexture(MaterialTextureType::Color, slot);
            RHI_Texture* texture_normal     = material->GetTexture(MaterialTextureType::Normal, slot);
            RHI_Texture* texture_alpha_mask = material->GetTexture(MaterialTextureType::AlphaMask, slot);

            // Alpha belongs to this material. Never merge it into a shared
            // color texture or publish that result in the source-only cache.
            if (texture_color && (texture_alpha_mask ||
                (texture_color->IsCompressedFormat() && material->GetProperty(MaterialProperty::NormalFromAlbedo) == 1.0f)) &&
                !texture_color->GetResourceFilePath().empty() &&
                FileSystem::IsSupportedImageFile(texture_color->GetResourceFilePath()))
            {
                shared_ptr<RHI_Texture> raw_color = make_shared<RHI_Texture>();
                raw_color->SetFlags(RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream);
                if (raw_color->LoadFromFile(texture_color->GetResourceFilePath()))
                {
                    material->SetTexture(MaterialTextureType::Color, raw_color.get(), slot, false);
                    texture_color = raw_color.get();
                }
            }

            // check for normal_from_albedo flag
            if (material->GetProperty(MaterialProperty::NormalFromAlbedo) == 1.0f && texture_color && !texture_color->IsCompressedFormat())
            {
                // get albedo dimensions
                uint32_t width     = texture_color->GetWidth();
                uint32_t height    = texture_color->GetHeight();
                uint32_t depth     = texture_color->GetDepth();
                uint32_t mip_count = texture_color->GetMipCount();

                // generate normal map name
                string normal_name = "normal_from_" + texture_color->GetObjectName() + "_slot" + to_string(slot);

                // check if normal map already exists
                shared_ptr<RHI_Texture> texture_normal_new = ResourceCache::GetByName<RHI_Texture>(normal_name);
                if (!texture_normal_new)
                {
                    texture_normal_new = make_shared<RHI_Texture>(
                        RHI_Texture_Type::Type2D,
                        width,
                        height,
                        depth,
                        mip_count,
                        RHI_Format::R8G8B8A8_Unorm,
                        RHI_Texture_Srv | RHI_Texture_Compress,
                        normal_name.c_str()
                    );
                    texture_normal_new->SetCompressionFormat(RHI_Format::BC5_Unorm);

                    // allocate mip
                    texture_normal_new->AllocateMip();

                    // generate normal map data
                    vector<byte> normal_data;
                    texture_processing::generate_normal_from_albedo(
                        texture_color->GetMip(0, 0)->bytes,
                        normal_data,
                        width,
                        height
                    );
                    texture_normal_new->GetMip(0, 0)->bytes = move(normal_data);

                    // cache the new texture, Material::PrepareForGpu uploads after releasing m_mutex
                    texture_normal_new->SetResourceFilePath(texture_color->GetObjectName() + "_normal_from_albedo.png"); // that's a hack, need to fix the ResourceCache to rely on a hash, not names and paths
                    texture_normal_new = ResourceCache::Cache<RHI_Texture>(texture_normal_new);
                }

                // set the new normal texture
                material->SetTexture(MaterialTextureType::Normal, texture_normal_new.get(), slot, false);
                material->SetPropertyRuntime(MaterialProperty::Normal, 1.0f);
                texture_normal = texture_normal_new.get();
            }

            // pack textures
            {
                // step 1: pack alpha mask into color alpha (resize if needed)
                if (texture_alpha_mask)
                {
                    if (!texture_color)
                    {
                        material->SetTexture(MaterialTextureType::Color, texture_alpha_mask, 0, false);
                    }
                    else
                    {
                        if (!texture_color->IsCompressedFormat() && !texture_alpha_mask->IsCompressedFormat())
                        {
                            if (texture_color->GetWidth() != texture_alpha_mask->GetWidth() || texture_color->GetHeight() != texture_alpha_mask->GetHeight())
                            {
                                vector<byte> resized_mask;
                                texture_processing::resize_texture(
                                    texture_alpha_mask->GetMip(0, 0)->bytes,
                                    texture_alpha_mask->GetWidth(),
                                    texture_alpha_mask->GetHeight(),
                                    texture_alpha_mask->GetChannelCount(),
                                    resized_mask,
                                    texture_color->GetWidth(),
                                    texture_color->GetHeight()
                                );
                                texture_processing::merge_alpha_mask_into_color_alpha(texture_color->GetMip(0, 0)->bytes, resized_mask);
                            }
                            else
                            {
                                texture_processing::merge_alpha_mask_into_color_alpha(texture_color->GetMip(0, 0)->bytes, texture_alpha_mask->GetMip(0, 0)->bytes);
                            }

                            // Keep the merged alpha during compression.
                            texture_color->SetFlag(RHI_Texture_Transparent, true);
                        }
                        else if (!texture_color->IsSemiTransparent())
                        {
                            SP_LOG_WARNING(
                                "material '%s': colour map '%s' was compressed before the alpha mask could be merged, alpha testing is lost",
                                material->GetObjectName().c_str(),
                                texture_color->GetObjectName().c_str()
                            );
                        }
                    }
                }

                pack_masks(material, slot, pending_key);
            }

            // mark non-packed material textures for compression with appropriate formats;
            // this runs after packing so the raw data has already been read for channel packing
            if (texture_color && !texture_color->IsCompressedFormat())
            {
                // The importer has already checked the source's alpha.
                texture_color->SetFlag(RHI_Texture_Compress);
                texture_color->SetCompressionFormat(texture_color->IsSemiTransparent() ? RHI_Format::BC3_Unorm : RHI_Format::BC7_Unorm);
            }

            if (texture_normal && !texture_normal->IsCompressedFormat())
            {
                texture_normal->SetFlag(RHI_Texture_Compress);
                texture_normal->SetCompressionFormat(RHI_Format::BC5_Unorm);
            }
        }
    }

    Material::Material() : IResource(ResourceType::Material)
    {
        m_object_size = sizeof(*this);
        m_textures.fill(nullptr);
        m_properties.fill(0.0f);

        SetProperty(MaterialProperty::ColorR,         1.0f);
        SetProperty(MaterialProperty::ColorG,         1.0f);
        SetProperty(MaterialProperty::ColorB,         1.0f);
        SetProperty(MaterialProperty::ColorA,         1.0f);
        SetProperty(MaterialProperty::Roughness,      1.0f);
        SetProperty(MaterialProperty::TextureTilingX, 1.0f);
        SetProperty(MaterialProperty::TextureTilingY, 1.0f);
        SetProperty(MaterialProperty::TextureInvertX, 0.0f);
        SetProperty(MaterialProperty::TextureInvertY, 0.0f);
        SetProperty(MaterialProperty::FlakeScale,     120.0f);
        SetProperty(MaterialProperty::PearlColorR,    1.0f);
        SetProperty(MaterialProperty::PearlColorG,    1.0f);
        SetProperty(MaterialProperty::PearlColorB,    1.0f);
        SetProperty(MaterialProperty::CoatTintR,      1.0f);
        SetProperty(MaterialProperty::CoatTintG,      1.0f);
        SetProperty(MaterialProperty::CoatTintB,      1.0f);
        // red travels furthest under skin, the radius stays 0 so nothing diffuses until a material asks for it
        SetProperty(MaterialProperty::SubsurfaceColorR, 1.0f);
        SetProperty(MaterialProperty::SubsurfaceColorG, 0.35f);
        SetProperty(MaterialProperty::SubsurfaceColorB, 0.18f);
        SetProperty(MaterialProperty::IridescenceThickness, 400.0f);
        SetProperty(MaterialProperty::Ior,            EnumToIor(MaterialIor::Glass));
        SetProperty(MaterialProperty::ThinWalled,     1.0f);
        // a black emissive color leaves the emission map untinted, so older files keep their look
        SetProperty(MaterialProperty::EmissiveIntensity, 1.0f);
        SetProperty(MaterialProperty::AlphaCutoff,    0.6f);
        SetProperty(MaterialProperty::WorldHeight,    1.0f);
        SetProperty(MaterialProperty::CullMode,       static_cast<float>(RHI_CullMode::Back));
        // the ground creeping over anything that sinks into it is the default, a material file written
        // before this property existed loads without the attribute and keeps this value
        SetProperty(MaterialProperty::TerrainBlend,          1.0f);
        SetProperty(MaterialProperty::TerrainBlendSharpness, 0.5f);
        SetProperty(MaterialProperty::TerrainCoating,         0.0f);
        SetProperty(MaterialProperty::TerrainCoatingScale,    3.0f);
    }

    void Material::ApplyPaintPreset(MaterialPaintPreset preset, const Color& color, bool save)
    {
        ResetPresetProperties(false);
        SetColorInternal(color, false);

        // Paint presets change the finish, not the UV layout of imported body maps.
        // FlakeScale is platelets per uv unit, the shaders derive the orange peel from it too.
        // The clear coat carries the gloss, so the base roughness is the pigment under it and
        // the body normal map stays off, the shaders put a procedural orange peel on the coat.
        switch (preset)
        {
            case MaterialPaintPreset::GlossSolid:
            {
                SetPropertyInternal(MaterialProperty::Roughness,           0.35f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           1.0f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.014f, false);
                SetPropertyInternal(MaterialProperty::Normal,              0.0f,   false);
                break;
            }
            case MaterialPaintPreset::Metallic:
            {
                SetPropertyInternal(MaterialProperty::Roughness,           0.4f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           1.0f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.035f, false);
                SetPropertyInternal(MaterialProperty::Normal,              0.0f,   false);
                SetPropertyInternal(MaterialProperty::FlakeStrength,       0.45f,  false);
                SetPropertyInternal(MaterialProperty::FlakeScale,          12000.0f, false);
                break;
            }
            case MaterialPaintPreset::Satin:
            {
                SetPropertyInternal(MaterialProperty::Roughness,           0.42f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.75f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.45f, false);
                SetPropertyInternal(MaterialProperty::Normal,              0.02f, false);
                break;
            }
            case MaterialPaintPreset::Matte:
            {
                SetPropertyInternal(MaterialProperty::Roughness, 0.82f, false);
                SetPropertyInternal(MaterialProperty::Sheen,     0.15f, false);
                SetPropertyInternal(MaterialProperty::Normal,    0.02f, false);
                break;
            }
            case MaterialPaintPreset::Pearl:
            {
                SetPropertyInternal(MaterialProperty::Roughness,           0.3f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           1.0f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.035f, false);
                SetPropertyInternal(MaterialProperty::Sheen,               0.25f,  false);
                SetPropertyInternal(MaterialProperty::Normal,              0.0f,   false);
                SetPropertyInternal(MaterialProperty::PearlStrength,       0.55f,  false);
                SetPropertyInternal(MaterialProperty::PearlColorR,         0.55f,  false);
                SetPropertyInternal(MaterialProperty::PearlColorG,         0.78f,  false);
                SetPropertyInternal(MaterialProperty::PearlColorB,         1.0f,   false);
                SetPropertyInternal(MaterialProperty::FlakeStrength,       0.3f,   false);
                SetPropertyInternal(MaterialProperty::FlakeScale,          12000.0f, false);
                break;
            }
            case MaterialPaintPreset::Candy:
            {
                SetPropertyInternal(MaterialProperty::Roughness,             0.3f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat,             1.0f,   false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness,   0.025f, false);
                SetPropertyInternal(MaterialProperty::SubsurfaceScattering,  0.18f,  false);
                SetPropertyInternal(MaterialProperty::Normal,                0.0f,   false);
                SetPropertyInternal(MaterialProperty::FlakeStrength,         0.5f,   false);
                SetPropertyInternal(MaterialProperty::FlakeScale,            12000.0f, false);
                SetPropertyInternal(MaterialProperty::CoatTintR,             1.0f, false);
                SetPropertyInternal(MaterialProperty::CoatTintG,             0.12f, false);
                SetPropertyInternal(MaterialProperty::CoatTintB,             0.04f, false);
                SetPropertyInternal(MaterialProperty::CoatTintStrength,      0.45f, false);
                break;
            }
            case MaterialPaintPreset::Chameleon:
            {
                SetPropertyInternal(MaterialProperty::Roughness,           0.3f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           1.0f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.035f, false);
                SetPropertyInternal(MaterialProperty::Sheen,               0.5f,  false);
                SetPropertyInternal(MaterialProperty::Normal,              0.0f,  false);
                SetPropertyInternal(MaterialProperty::PearlStrength,       0.9f,  false);
                SetPropertyInternal(MaterialProperty::PearlColorR,         0.25f, false);
                SetPropertyInternal(MaterialProperty::PearlColorG,         0.9f,  false);
                SetPropertyInternal(MaterialProperty::PearlColorB,         1.0f,  false);
                SetPropertyInternal(MaterialProperty::CoatTintR,           0.55f, false);
                SetPropertyInternal(MaterialProperty::CoatTintG,           0.2f,  false);
                SetPropertyInternal(MaterialProperty::CoatTintB,           1.0f,  false);
                SetPropertyInternal(MaterialProperty::CoatTintStrength,    0.25f, false);
                SetPropertyInternal(MaterialProperty::FlakeStrength,       0.35f, false);
                SetPropertyInternal(MaterialProperty::FlakeScale,          12000.0f, false);
                break;
            }
            case MaterialPaintPreset::Max:
            default:
            {
                SP_ASSERT_MSG(false, "Unknown material paint preset");
                break;
            }
        }

        SetPropertyInternal(MaterialProperty::PaintPreset,   static_cast<float>(preset) + 1.0f, false);
        SetPropertyInternal(MaterialProperty::SurfacePreset, 0.0f, false);

        if (save)
        {
            SaveEdit();
        }
    }

    void Material::ApplySurfacePreset(MaterialSurfacePreset preset, bool save)
    {
        ResetPresetProperties(false);

        switch (preset)
        {
            case MaterialSurfacePreset::GlassClear:
            {
                SetPropertyInternal(MaterialProperty::AlphaBlend, 0.0f, false);
                SetColorInternal(Color(0.85f, 0.95f, 1.0f, 0.12f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.02f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.0f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.02f, false);
                SetPropertyInternal(MaterialProperty::Ior,                 EnumToIor(MaterialIor::Glass), false);
                SetPropertyInternal(MaterialProperty::ThinWalled,           1.0f, false);
                SetPropertyInternal(MaterialProperty::Absorption,          0.15f, false);
                SetPropertyInternal(MaterialProperty::Thickness,           0.006f, false);
                break;
            }
            case MaterialSurfacePreset::GlassTinted:
            {
                SetPropertyInternal(MaterialProperty::AlphaBlend, 0.0f, false);
                SetColorInternal(Color(0.08f, 0.1f, 0.12f, 0.35f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.04f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.0f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.04f, false);
                SetPropertyInternal(MaterialProperty::Ior,                 EnumToIor(MaterialIor::Glass), false);
                SetPropertyInternal(MaterialProperty::ThinWalled,           1.0f, false);
                SetPropertyInternal(MaterialProperty::Absorption,          1.2f,  false);
                SetPropertyInternal(MaterialProperty::Thickness,           0.006f, false);
                break;
            }
            case MaterialSurfacePreset::HeadlightLens:
            {
                SetPropertyInternal(MaterialProperty::AlphaBlend, 0.0f, false);
                SetColorInternal(Color(1.0f, 0.96f, 0.82f, 0.25f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.06f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.0f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.06f, false);
                SetPropertyInternal(MaterialProperty::Ior,                 EnumToIor(MaterialIor::Glass), false);
                SetPropertyInternal(MaterialProperty::ThinWalled,           1.0f, false);
                SetPropertyInternal(MaterialProperty::Absorption,          0.35f, false);
                SetPropertyInternal(MaterialProperty::Thickness,           0.012f, false);
                break;
            }
            case MaterialSurfacePreset::TaillightLens:
            {
                SetPropertyInternal(MaterialProperty::AlphaBlend, 0.0f, false);
                SetColorInternal(Color(1.0f, 0.04f, 0.02f, 0.4f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.1f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.0f,  false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.12f, false);
                SetPropertyInternal(MaterialProperty::Ior,                 EnumToIor(MaterialIor::Glass), false);
                SetPropertyInternal(MaterialProperty::ThinWalled,           1.0f, false);
                SetPropertyInternal(MaterialProperty::Absorption,          2.5f,  false);
                SetPropertyInternal(MaterialProperty::Thickness,           0.01f, false);
                break;
            }
            case MaterialSurfacePreset::RubberTire:
            {
                SetColorInternal(Color(0.015f, 0.014f, 0.013f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness, 0.92f, false);
                SetPropertyInternal(MaterialProperty::Normal,    0.35f, false);
                break;
            }
            case MaterialSurfacePreset::CarbonFiber:
            {
                // a weave map already carries the dark fiber albedo, the flat tint only stands in for a missing one
                const float tint = HasTextureOfType(MaterialTextureType::Color) ? 0.6f : 0.015f;
                SetColorInternal(Color(tint, tint * 1.05f, tint * 1.1f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.38f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.65f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.18f, false);
                SetPropertyInternal(MaterialProperty::Anisotropic,         0.7f,  false);
                SetPropertyInternal(MaterialProperty::AnisotropicRotation, 0.125f, false);
                SetPropertyInternal(MaterialProperty::Normal,              0.25f, false);
                break;
            }
            case MaterialSurfacePreset::Chrome:
            {
                SetColorInternal(Color(0.95f, 0.94f, 0.92f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness, 0.05f, false);
                SetPropertyInternal(MaterialProperty::Metalness, 1.0f,  false);
                break;
            }
            case MaterialSurfacePreset::PolishedMetal:
            {
                SetColorInternal(Color(0.72f, 0.7f, 0.66f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness, 0.22f, false);
                SetPropertyInternal(MaterialProperty::Metalness, 1.0f,  false);
                break;
            }
            case MaterialSurfacePreset::BrakeDisc:
            {
                SetColorInternal(Color(0.62f, 0.6f, 0.56f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.36f, false);
                SetPropertyInternal(MaterialProperty::Metalness,           1.0f,  false);
                SetPropertyInternal(MaterialProperty::Anisotropic,         1.0f,  false);
                SetPropertyInternal(MaterialProperty::AnisotropicRotation, 0.2f,  false);
                break;
            }
            case MaterialSurfacePreset::Leather:
            {
                SetColorInternal(Color(0.035f, 0.03f, 0.026f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,      0.75f,  false);
                SetPropertyInternal(MaterialProperty::Sheen,          1.0f,   false);
                SetPropertyInternal(MaterialProperty::SheenColorR,    0.05f,  false);
                SetPropertyInternal(MaterialProperty::SheenColorG,    0.046f, false);
                SetPropertyInternal(MaterialProperty::SheenColorB,    0.042f, false);
                SetPropertyInternal(MaterialProperty::SheenRoughness, 0.45f,  false);
                SetPropertyInternal(MaterialProperty::Normal,         0.08f,  false);
                break;
            }
            case MaterialSurfacePreset::BlackPlastic:
            {
                SetColorInternal(Color(0.006f, 0.006f, 0.006f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,           0.55f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat,           0.25f, false);
                SetPropertyInternal(MaterialProperty::Clearcoat_Roughness, 0.35f, false);
                break;
            }
            case MaterialSurfacePreset::EmissiveRedLight:
            {
                // keep saturated red chroma, strength stays well below the 100k nit full scale so bloom stays red
                SetColorInternal(Color(1.0f, 0.02f, 0.01f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,          0.2f, false);
                SetPropertyInternal(MaterialProperty::EmissiveFromAlbedo, 0.02f, false);
                break;
            }
            case MaterialSurfacePreset::EmissiveWhiteLight:
            {
                SetColorInternal(Color(1.0f, 0.86f, 0.58f, 1.0f), false);
                SetPropertyInternal(MaterialProperty::Roughness,          0.15f, false);
                SetPropertyInternal(MaterialProperty::EmissiveFromAlbedo, 1.0f, false);
                break;
            }
            case MaterialSurfacePreset::Max:
            default:
            {
                SP_ASSERT_MSG(false, "Unknown material surface preset");
                break;
            }
        }

        SetPropertyInternal(MaterialProperty::PaintPreset,   0.0f, false);
        SetPropertyInternal(MaterialProperty::SurfacePreset, static_cast<float>(preset) + 1.0f, false);

        if (save)
        {
            SaveEdit();
        }
    }

    shared_ptr<Material> Material::Clone(const string& resource_name) const
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        shared_ptr<Material> clone = make_shared<Material>();
        clone->SetResourceName(resource_name);
        clone->SetPersistent(false);
        clone->m_textures      = m_textures;
        clone->m_texture_owners = m_texture_owners;
        clone->m_properties    = m_properties;
        clone->m_packed_from_disk = m_packed_from_disk;
        clone->m_flags         = m_flags;
        clone->m_needs_repack  = false;
        clone->m_resource_state.store(
            ResourceState::PreparedForGpu,
            memory_order_release
        );
        clone->m_object_size   = sizeof(*clone);

        return clone;
    }

    bool Material::LoadFromFile(const string& file_path)
    {
        pugi::xml_document doc;
        pugi::xml_parse_result result = doc.load_file(file_path.c_str());
        if (!result)
        {
            SP_LOG_ERROR("Failed to load XML file %s, pugi: %s", file_path.c_str(), result.description());
            return false;
        }

        pugi::xml_node node_material = doc.child("Material");
        if (!node_material)
        {
            SP_LOG_ERROR("Material file missing root node: %s", file_path.c_str());
            return false;
        }

        SetResourceFilePath(file_path);

        // load properties
        for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); ++i)
        {
            const char* attribute_name = material_property_to_char_ptr(static_cast<MaterialProperty>(i));
            if (pugi::xml_node property_node = node_material.child(attribute_name))
            {
                m_properties[i] = property_node.text().as_float();
            }
        }

        // only the Water component and the rivers of a terrain make water, a material file that claims to be water is a flat
        // imitation without waves, wakes or depth. Both build their material in code and never read one
        float& is_water = m_properties[static_cast<uint32_t>(MaterialProperty::IsWater)];
        if (is_water != 0.0f)
        {
            SP_LOG_WARNING("\"%s\" imitates water and is drawn as plain glass, use an entity with a Water component instead", file_path.c_str());
            is_water = 0.0f;
        }

        // Preserve the former thin/thick convention only for files without an explicit classification.
        // Thickness alone cannot distinguish a thin pane from a small closed dielectric volume.
        if (!node_material.child("thin_walled"))
        {
            m_properties[static_cast<uint32_t>(MaterialProperty::ThinWalled)] =
                GetProperty(MaterialProperty::Thickness) < 0.05f ? 1.0f : 0.0f;
        }

        // Upgrade older vegetation materials loaded directly from a world, which
        // never pass through the model importer or terrain scatter. A saved flag
        // (including an explicit zero) takes precedence over the naming convention.
        if (!node_material.child("is_foliage"))
        {
            const string material_name = filesystem::path(file_path).stem().string();
            const bool foliage = material_name.find("_foliage") != string::npos ||
                material_name.find("_flower") != string::npos ||
                GetProperty(MaterialProperty::IsGrassBlade) != 0.0f ||
                GetProperty(MaterialProperty::IsFlower) != 0.0f;
            if (foliage)
            {
                m_properties[static_cast<uint32_t>(MaterialProperty::IsFoliage)] = 1.0f;
                m_properties[static_cast<uint32_t>(MaterialProperty::SubsurfaceScattering)] =
                    max(GetProperty(MaterialProperty::SubsurfaceScattering), 0.52f);
                m_properties[static_cast<uint32_t>(MaterialProperty::CullMode)] = static_cast<float>(RHI_CullMode::None);
            }
        }
        bump_revision();

        pugi::xml_node textures_node = node_material.child("textures");
        auto texture_node = [&textures_node](const MaterialTextureType type, const uint32_t slot)
        {
            const string node_name = "texture_" + to_string(static_cast<uint32_t>(type) * slots_per_texture + slot);
            return textures_node.child(node_name.c_str());
        };
        auto texture_path_of = [&texture_node](const MaterialTextureType type, const uint32_t slot)
        {
            return string(texture_node(type, slot).attribute("texture_path").as_string());
        };

        // Prefer the editable sources when every mask can be regenerated. Keep
        // native maps for legacy materials without a complete set of originals.
        array<bool, slots_per_texture> packed_reused = {};
        array<uint64_t, slots_per_texture> pending_packed_keys = {};
        array<string, slots_per_texture> native_paths;
        for (uint8_t slot = 0; slot < slots_per_texture; ++slot)
        {
            array<string, 4> paths;
            bool has_named_source = false;
            for (size_t i = 0; i < paths.size(); ++i)
            {
                paths[i] = texture_path_of(texture_processing::packed_types[i], slot);
                if (paths[i].empty() && *texture_node(texture_processing::packed_types[i], slot).attribute("texture_name").as_string())
                    has_named_source = true;
            }

            shared_ptr<RHI_Texture> packed;
            if (!has_named_source)
                packed = texture_processing::load_packed(*this, slot, paths, pending_packed_keys[slot]);
            if (!packed)
            {
                native_paths[slot] = find_saved_packed_texture(file_path, texture_path_of(MaterialTextureType::Packed, slot), slot);
                if (!pending_packed_keys[slot] && !native_paths[slot].empty())
                    packed = ResourceCache::Load<RHI_Texture>(native_paths[slot], RHI_Texture_Stream);
            }
            if (packed && packed->IsCompressedFormat() && packed->HasData())
            {
                SetTexture(MaterialTextureType::Packed, packed.get(), slot, false);
                packed_reused[slot] = true;
            }
        }

        // pre-scan which slots carry an alpha mask so color maps without alpha-mask merges can hit the direct compressed cache
        array<bool, slots_per_texture> slot_has_alpha_mask = {};
        for (uint32_t slot = 0; slot < slots_per_texture; ++slot)
        {
            if (!texture_path_of(MaterialTextureType::AlphaMask, slot).empty())
            {
                slot_has_alpha_mask[slot] = true;
            }
        }
        const bool normal_from_albedo = GetProperty(MaterialProperty::NormalFromAlbedo) == 1.0f;

        // load textures, packed ones were resolved above
        for (uint32_t type = 0; type < static_cast<uint32_t>(MaterialTextureType::Max); ++type)
        {
            if (static_cast<MaterialTextureType>(type) == MaterialTextureType::Packed)
            {
                continue;
            }

            for (uint32_t slot = 0; slot < slots_per_texture; ++slot)
            {
                pugi::xml_node node_texture = texture_node(static_cast<MaterialTextureType>(type), slot);
                if (!node_texture)
                {
                    continue;
                }

                string tex_name = node_texture.attribute("texture_name").as_string();
                string tex_path = node_texture.attribute("texture_path").as_string();

                // by path first since paths are unique, names like normal collide and procedural textures have no file behind them
                shared_ptr<RHI_Texture> texture;
                if (!tex_path.empty())
                {
                    const bool source_of_packed =
                        packed_reused[slot] &&
                        type != static_cast<uint32_t>(MaterialTextureType::Color) &&
                        IsPackableTextureType(static_cast<MaterialTextureType>(type)) &&
                        type != static_cast<uint32_t>(MaterialTextureType::AlphaMask);

                    // Source bindings also tell the renderer which packed channels
                    // to use when a legacy file has outlived its source images.
                    if (source_of_packed)
                    {
                        texture = texture_processing::mask_placeholder(tex_path);
                    }
                    else if (FileSystem::Exists(tex_path))
                    {
                        uint32_t load_flags = RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream;
                        const auto tex_type = static_cast<MaterialTextureType>(type);
                        if (tex_type == MaterialTextureType::Normal)
                        {
                            load_flags |= RHI_Texture_Compress | RHI_Texture_CompressBc5;
                        }
                        else if (tex_type == MaterialTextureType::Emission ||
                                 (tex_type == MaterialTextureType::Color && !slot_has_alpha_mask[slot] && !normal_from_albedo))
                        {
                            load_flags |= RHI_Texture_Compress;
                        }
                        texture = ResourceCache::Load<RHI_Texture>(tex_path, load_flags);
                    }
                }

                if (!texture && tex_path.empty() && !tex_name.empty())
                {
                    texture = ResourceCache::GetByName<RHI_Texture>(tex_name);
                }

                if (texture)
                {
                    SetTexture(static_cast<MaterialTextureType>(type), texture.get(), slot, false);
                }
            }
        }

        // A file can exist yet fail to decode. Never replace a usable saved
        // texture or publish an incomplete result under the source recipe.
        for (uint8_t slot = 0; slot < slots_per_texture; ++slot)
        {
            if (!pending_packed_keys[slot]) continue;
            for (const auto type : texture_processing::packed_types)
            {
                const string path = texture_path_of(type, slot);
                if (path.empty() || GetTexture(type, slot)) continue;
                pending_packed_keys[slot] = 0;
                if (!native_paths[slot].empty())
                {
                    auto packed = ResourceCache::Load<RHI_Texture>(native_paths[slot], RHI_Texture_Stream);
                    if (packed && packed->IsCompressedFormat() && packed->HasData())
                    {
                        for (const auto channel : texture_processing::packed_types)
                        {
                            const string source = texture_path_of(channel, slot);
                            if (source.empty() || GetTexture(channel, slot)) continue;
                            auto placeholder = texture_processing::mask_placeholder(source);
                            SetTexture(channel, placeholder.get(), slot, false);
                        }
                        SetTexture(MaterialTextureType::Packed, packed.get(), slot, false);
                        packed_reused[slot] = true;
                    }
                }
                break;
            }
        }

        // Procedural masks may have no original image to bind on reload. The
        // native header records which channels the renderer should sample.
        for (uint8_t slot = 0; slot < slots_per_texture; ++slot)
        {
            auto* packed = GetTexture(MaterialTextureType::Packed, slot);
            if (!packed_reused[slot] || !packed || !packed->IsPersistent() || !(packed->GetFlags() & RHI_Texture_Packed)) continue;
            for (size_t i = 0; i < texture_processing::packed_types.size(); ++i)
            {
                const auto type = texture_processing::packed_types[i];
                if (!(packed->GetFlags() & texture_processing::packed_flags[i]) || GetTexture(type, slot)) continue;
                auto placeholder = make_shared<RHI_Texture>();
                placeholder->SetObjectName(texture_node(type, slot).attribute("texture_name").as_string());
                SetTexture(type, placeholder.get(), slot, false);
            }
        }

        // set after the sources, SetTexture clears it for every packed source it assigns
        m_packed_from_disk  = packed_reused;
        m_packed_cache_keys = pending_packed_keys;
        m_object_size       = sizeof(*this);
        return true;
    }

    Material::ScopedEdit::ScopedEdit(Material& material) : m_material(material)
    {
        lock_guard<recursive_mutex> lock(m_material.m_mutex);
        ++m_material.m_save_defer_count;
    }

    Material::ScopedEdit::~ScopedEdit()
    {
        bool save;
        {
            lock_guard<recursive_mutex> lock(m_material.m_mutex);
            save = --m_material.m_save_defer_count == 0 && m_material.m_save_deferred;
            if (save) m_material.m_save_deferred = false;
        }
        if (save) m_material.SaveToFile(m_material.GetResourceFilePath());
    }

    void Material::SaveEdit()
    {
        // A load sets up shared materials for whatever uses them, that is not an edit of the asset. The importer writes
        // through ScopedEdit, and a material without a file still gets one.
        {
            lock_guard<recursive_mutex> lock(m_mutex);
            if (m_save_defer_count == 0 && World::IsLoadingFromFile() && FileSystem::Exists(GetResourceFilePath())) return;
        }
        SaveToFile(GetResourceFilePath());
    }

    void Material::SaveToFile(const string& file_path)
    {
        {
            lock_guard<recursive_mutex> lock(m_mutex);
            if (m_save_defer_count != 0 && file_path == GetResourceFilePath())
            {
                m_save_deferred = true;
                return;
            }
        }
        try
        {
            if (auto save = CreateSaveTask(file_path)) save();
        }
        catch (const exception& error) { SP_LOG_ERROR("Resource save failed: %s", error.what()); }
    }

    function<void()> Material::CreateSaveTask(const string& file_path)
    {
        // skip when called without a resolved path, runtime clones must not dump xml
        if (file_path.empty() || !IsPersistent())
        {
            return {};
        }

        // Capture values while material preparation is excluded.
        lock_guard<recursive_mutex> snapshot_lock(m_mutex);

        SetResourceFilePath(file_path);
        auto document = make_shared<pugi::xml_document>();
        auto& doc = *document;
        pugi::xml_node material_node = doc.append_child("Material");

        // save properties
        for (uint32_t i = 0; i < static_cast<uint32_t>(MaterialProperty::Max); ++i)
        {
            const char* attribute_name = material_property_to_char_ptr(static_cast<MaterialProperty>(i));
            material_node.append_child(attribute_name).text().set(m_properties[i]);
        }

        // save textures, the packed entry is a hint for LoadFromFile and is only written once the world has saved the file,
        // a runtime packed texture has no file behind it and would show up as a missing dependency
        pugi::xml_node textures_node = material_node.append_child("textures");
        textures_node.append_attribute("count").set_value(static_cast<uint32_t>(m_textures.size()));
        for (uint32_t type = 0; type < static_cast<uint32_t>(MaterialTextureType::Max); ++type)
        {
            const bool is_packed = static_cast<MaterialTextureType>(type) == MaterialTextureType::Packed;
            for (uint32_t slot = 0; slot < slots_per_texture; ++slot)
            {
                uint32_t index       = type * slots_per_texture + slot;
                RHI_Texture* texture = m_textures[index];
                // Entering play can autosave a material without saving its generated
                // textures. Only a world save can publish a pending packed file.
                if (is_packed && texture && (!texture->IsPersistent() ||
                    (!(World::IsSaving() && texture->CanSaveToFile()) && !FileSystem::Exists(texture->GetResourceFilePath()))))
                {
                    texture = nullptr;
                }

                string node_name = "texture_" + to_string(index);
                pugi::xml_node texture_node = textures_node.append_child(node_name.c_str());
                texture_node.append_attribute("texture_type").set_value(type);
                texture_node.append_attribute("texture_slot").set_value(slot);
                texture_node.append_attribute("texture_name").set_value(texture ? texture->GetObjectName().c_str() : "");
                texture_node.append_attribute("texture_path").set_value(texture ? texture->GetResourceFilePath().c_str() : "");
            }
        }

        static const auto defaults = Material().m_properties;
        return [file_path, document]
        {
            lock_guard<mutex> file_lock(save_mutex_for(file_path));
            auto& doc = *document;
            if (is_same_on_disk(file_path, doc, defaults)) return;
            // atomic write so a reader on another thread never observes a truncated file
            const string tmp_path = file_path + ".tmp";
            if (!doc.save_file(tmp_path.c_str()))
            {
                SP_LOG_ERROR("Failed to write %s", tmp_path.c_str());
                throw runtime_error("Failed to write material: " + file_path);
            }

            std::error_code ec;
            std::filesystem::rename(tmp_path, file_path, ec);
            if (ec)
            {
                // fall back to copy + remove for cross volume cases
                std::filesystem::copy_file(tmp_path, file_path, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) throw runtime_error("Failed to commit material: " + file_path + ": " + ec.message());
                std::filesystem::remove(tmp_path, ec);
                if (ec)
                {
                    SP_LOG_ERROR("Failed to commit %s, %s", file_path.c_str(), ec.message().c_str());
                }
            }
        };
    }

    void Material::SetTexture(const MaterialTextureType texture_type, RHI_Texture* texture, const uint8_t slot, const bool auto_adjust_multiplier)
    {
        SP_ASSERT(slot < slots_per_texture);

        bool should_prepare = false;
        bool texture_changed = false;
        {
            lock_guard<recursive_mutex> lock(m_mutex);

            // calculate the actual array index based on texture type and slot
            uint32_t array_index = (static_cast<uint32_t>(texture_type) * slots_per_texture) + slot;

            // check if the texture is actually changing
            RHI_Texture* previous_texture = m_textures[array_index];
            texture_changed = (previous_texture != texture);

            m_textures[array_index] = texture;

            if (texture_changed)
            {
                // Preserve borrowed textures as well as those supplied by a shared owner.
                m_texture_owners[array_index] = texture ? shared_ptr<RHI_Texture>(texture->weak_from_this().lock(), texture) : nullptr;
                bump_revision();
            }

            // mark for repacking if this texture type contributes to the packed texture and actually changed
            if (texture_changed && IsPackableTextureType(texture_type))
            {
                m_needs_repack = true;

                // a packed texture loaded from disk is only valid for the sources it was built from
                if (texture_type != MaterialTextureType::Color && texture_type != MaterialTextureType::AlphaMask)
                {
                    m_packed_from_disk[slot]  = false;
                    m_packed_cache_keys[slot] = 0;
                }

                // if already prepared for gpu, schedule async repack outside the lock
                if (m_resource_state == ResourceState::PreparedForGpu && !m_setting_packed_sources)
                {
                    should_prepare = true;
                }
            }
        }

        if (should_prepare)
        {
            PrepareForGpu();
        }

        if (auto_adjust_multiplier)
        {
            if (texture_type == MaterialTextureType::Metalness)
            {
                SetProperty(MaterialProperty::Metalness, 1.0f);
            }
            else if (texture_type == MaterialTextureType::Normal)
            {
                SetProperty(MaterialProperty::Normal, 1.0f);
            }
            else if (texture_type == MaterialTextureType::Roughness)
            {
                SetProperty(MaterialProperty::Roughness, 1.0f);
            }
            else if (texture_type == MaterialTextureType::Height)
            {
                SetProperty(MaterialProperty::Height, 1.0f);
            }
        }

        // Rebinding a shared wheel/prop texture is not an asset edit. Multiplier
        // changes above save through SetProperty; only a changed texture needs
        // this additional save (loading keeps auto_adjust_multiplier false).
        if (auto_adjust_multiplier && texture_changed)
        {
            SaveEdit();
        }
    }

    void Material::SetTexture(const MaterialTextureType texture_type, shared_ptr<RHI_Texture> texture, const uint8_t slot)
    {
        SetTexture(texture_type, texture.get(), slot);
    }

    void Material::SetTexture(const MaterialTextureType texture_type, const string& file_path, const uint8_t slot)
    {
        uint32_t load_flags = RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream;
        if (texture_type == MaterialTextureType::Normal)
        {
            load_flags |= RHI_Texture_Compress | RHI_Texture_CompressBc5;
        }
        else if (texture_type == MaterialTextureType::Emission)
        {
            load_flags |= RHI_Texture_Compress;
        }
        else if (texture_type == MaterialTextureType::Color &&
                 !GetTexture(MaterialTextureType::AlphaMask, slot) &&
                 GetProperty(MaterialProperty::NormalFromAlbedo) != 1.0f)
        {
            load_flags |= RHI_Texture_Compress;
        }
        SetTexture(texture_type, ResourceCache::Load<RHI_Texture>(file_path, load_flags), slot);
    }

    void Material::SetPackedSources(
        const uint8_t slot,
        const string& occlusion_path,
        const string& roughness_path,
        const string& metalness_path,
        const string& height_path
    )
    {
        SP_ASSERT(slot < slots_per_texture);
        const array<string, 4> paths = { occlusion_path, roughness_path, metalness_path, height_path };
        uint64_t pending_key = 0;
        auto packed = texture_processing::load_packed(*this, slot, paths, pending_key);
        array<shared_ptr<RHI_Texture>, 4> sources;
        for (size_t i = 0; i < paths.size(); ++i)
        {
            if (paths[i].empty()) continue;
            constexpr uint32_t flags = RHI_Texture_Srv | RHI_Texture_DeferUpload | RHI_Texture_Stream;
            if (packed)
            {
                sources[i] = texture_processing::mask_placeholder(paths[i]);
            }
            else
            {
                sources[i] = ResourceCache::Load<RHI_Texture>(paths[i], flags);
                if (!sources[i]) pending_key = 0;
            }
        }

        // Bind the complete set before a prepared material can repack. In
        // particular a removed mask must not survive in the old channel layout.
        ScopedEdit edit(*this);
        bool prepare = false;
        {
            lock_guard<recursive_mutex> lock(m_mutex);
            m_setting_packed_sources = true;
            for (size_t i = 0; i < paths.size(); ++i)
            {
                if (!sources[i] && GetTexture(texture_processing::packed_types[i], slot)) m_save_deferred = true;
                SetTexture(texture_processing::packed_types[i], sources[i].get(), slot, sources[i] != nullptr);
            }
            m_setting_packed_sources = false;
            SetTexture(MaterialTextureType::Packed, packed.get(), slot, false);
            m_packed_from_disk[slot]  = packed != nullptr;
            m_packed_cache_keys[slot] = pending_key;
            m_needs_repack = true;
            prepare = m_resource_state == ResourceState::PreparedForGpu;
        }
        if (prepare) PrepareForGpu();
    }

    bool Material::HasTextureOfType(const string& path) const
    {
        for (const auto& texture : m_textures)
        {
            if (!texture)
            {
                continue;
            }

            if (texture->GetResourceFilePath() == path)
                return true;
        }

        return false;
    }

    bool Material::HasTextureOfType(const MaterialTextureType texture_type) const
    {
        for (uint32_t slot = 0; slot < slots_per_texture; slot++)
        {
            if (m_textures[static_cast<uint32_t>(texture_type) * slots_per_texture + slot] != nullptr)
                return true;
        }

        return false;
    }

    string Material::GetTexturePathByType(const MaterialTextureType texture_type, const uint8_t slot)
    {
        RHI_Texture* texture = m_textures[static_cast<uint32_t>(texture_type) * slots_per_texture + slot];
        return texture ? texture->GetResourceFilePath() : "";
    }

    vector<string> Material::GetTexturePaths()
    {
        vector<string> paths;
        for (const auto& texture : m_textures)
        {
            if (!texture)
            {
                continue;
            }

            paths.emplace_back(texture->GetResourceFilePath());
        }

        return paths;
    }

    RHI_Texture* Material::GetTexture(const MaterialTextureType texture_type, const uint8_t slot)
    {
        // unlocked read, IsAlphaTested/sort/draw call this every frame and a mutex there costs milliseconds
        // writers (SetTexture/PrepareForGpu) still take m_mutex
        return m_textures[(static_cast<uint32_t>(texture_type) * slots_per_texture) + slot];
    }

    Material::TextureBindings Material::GetTextureBindings() const
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        return m_texture_owners;
    }

    static bool is_sampled_directly(Material* material, RHI_Texture* texture)
    {
        static constexpr MaterialTextureType sampled_types[] =
        {
            MaterialTextureType::Color, MaterialTextureType::Normal, MaterialTextureType::Emission, MaterialTextureType::Packed
        };

        for (MaterialTextureType type : sampled_types)
        {
            for (uint8_t slot = 0; slot < Material::slots_per_texture; slot++)
            {
                if (material->GetTexture(type, slot) == texture)
                {
                    return true;
                }
            }
        }

        return false;
    }

    // a cpu only source can also be another slot's sampled map, e.g. an import that wired the colour map into metalness
    static bool is_sampled_by_any_material(Material* self, RHI_Texture* texture)
    {
        if (is_sampled_directly(self, texture))
        {
            return true;
        }

        for (const shared_ptr<IResource>& resource : ResourceCache::GetByType(ResourceType::Material))
        {
            Material* material = static_cast<Material*>(resource.get());
            if (material && material != self && is_sampled_directly(material, texture))
            {
                return true;
            }
        }

        return false;
    }

    void Material::PrepareForGpu()
    {
        // keep alive if owned by shared_ptr so sync gpu work cannot free this mid-call
        shared_ptr<IResource> self_keep_alive = weak_from_this().lock();

        TextureBindings textures;
        array<uint64_t, slots_per_texture> packed_keys = {};
        {
            lock_guard<recursive_mutex> lock(m_mutex);

            // skip if already preparing or if no repack is needed for already-prepared materials
            if (m_resource_state == ResourceState::PreparingForGpu)
            {
                return;
            }

            bool is_repack = m_resource_state == ResourceState::PreparedForGpu;
            if (is_repack && !m_needs_repack)
            {
                return;
            }

            m_resource_state = ResourceState::PreparingForGpu;

            // pack textures (this happens synchronously to ensure data is ready)
            for (uint8_t slot = 0; slot < GetUsedSlotCount(); slot++)
            {
                texture_processing::pack_textures(this, slot, m_packed_cache_keys[slot]);
            }

            m_needs_repack = false;
            textures       = m_texture_owners;
            packed_keys    = m_packed_cache_keys;
            m_packed_cache_keys.fill(0);
        }

        // gpu prep outside the material lock, ImmediateExecution and compress can take a while
        // packed channels stay cpu-only after packing, shaders read occlusion/roughness/metalness/height from packed
        for (uint32_t type = 0; type < static_cast<uint32_t>(MaterialTextureType::Max); type++)
        {
            const bool cpu_only =
                type == static_cast<uint32_t>(MaterialTextureType::Roughness) ||
                type == static_cast<uint32_t>(MaterialTextureType::Metalness) ||
                type == static_cast<uint32_t>(MaterialTextureType::Occlusion) ||
                type == static_cast<uint32_t>(MaterialTextureType::Height) ||
                type == static_cast<uint32_t>(MaterialTextureType::AlphaMask);

            for (uint32_t slot = 0; slot < slots_per_texture; slot++)
            {
                RHI_Texture* texture =
                    textures[type * slots_per_texture + slot].get();
                if (!texture)
                {
                    continue;
                }

                if (cpu_only)
                {
                    if (texture->GetRhiResource() && !is_sampled_by_any_material(this, texture))
                    {
                        texture->ReleaseGpuResources();
                    }
                    continue;
                }

                if (texture->GetResourceState() == ResourceState::Max)
                {
                    texture->PrepareForGpu(true);
                }

                if (type == static_cast<uint32_t>(MaterialTextureType::Packed) &&
                    packed_keys[slot] && texture->IsCompressedFormat() && texture->HasData() &&
                    texture->GetResourceState() == ResourceState::PreparedForGpu)
                {
                    // Publish only completed, immutable maps. If workers raced to
                    // build the same recipe, keep the first one and drop the copy.
                    const uint64_t packed_key = packed_keys[slot];
                    auto shared = ResourceCache::Cache(textures[type * slots_per_texture + slot]);
                    if (shared && shared.get() != texture)
                    {
                        lock_guard<recursive_mutex> lock(m_mutex);
                        if (GetTexture(MaterialTextureType::Packed, slot) == texture)
                            SetTexture(MaterialTextureType::Packed, shared.get(), slot, false);
                        continue;
                    }
                    if (!shared || World::GetResourceDirectory().empty()) continue;
                    texture->SaveCachedMips(
                        generated_cache::Path(World::GetResourceDirectory(), "packed_textures", packed_key),
                        packed_key, texture->GetFlags() & texture_processing::packed_flags_mask
                    );
                }
            }
        }

        bool needs_repack = false;
        {
            lock_guard<recursive_mutex> lock(m_mutex);
            m_resource_state = ResourceState::PreparedForGpu;
            needs_repack     = m_needs_repack;
            if (!needs_repack)
            {
                for (uint8_t slot = 0; slot < slots_per_texture; ++slot)
                {
                    auto* packed = GetTexture(MaterialTextureType::Packed, slot);
                    if (packed && (packed->GetFlags() & RHI_Texture_PackedCache) && packed->IsCompressedFormat())
                        m_packed_from_disk[slot] = true;
                }
            }
        }

        // textures set during preparation, repack once more
        if (needs_repack)
        {
            PrepareForGpu();
        }
    }

    uint32_t Material::GetUsedSlotCount() const
    {
        // array to track highest used slot for each texture type
        uint32_t max_used_slot[static_cast<size_t>(MaterialTextureType::Max)] = { 0 };

        // iterate through each texture type
        for (size_t type = 0; type < static_cast<size_t>(MaterialTextureType::Max); type++)
        {
            // check each slot for this type
            for (uint32_t slot = 0; slot < slots_per_texture; ++slot)
            {
                // calculate array index using the helper function
                uint32_t index = (static_cast<uint32_t>(type) * slots_per_texture) + slot;

                // if this slot has a texture, update the max used slot for this type
                if (m_textures[index])
                {
                    max_used_slot[type] = slot + 1; // +1 because we want count, not index
                }
            }
        }

        // return the maximum used slot count across all texture types (minimum of 1)
        return max<uint32_t>(*max_element(begin(max_used_slot), end(max_used_slot)), 1);
    }

    void Material::SetPropertyInternal(MaterialProperty property_type, float value, bool save)
    {
        if (m_properties[static_cast<uint32_t>(property_type)] == value)
        {
            return;
        }

        if (property_type == MaterialProperty::ColorA)
        {
            // if an object switches from opaque to transparent or vice versa, make the world update so that the renderer
            // goes through the entities and makes the ones that use this material, render in the correct mode.
            float current_alpha = m_properties[static_cast<uint32_t>(property_type)];
            if ((current_alpha != 1.0f && value == 1.0f) || (current_alpha == 1.0f && value != 1.0f))
            {
                RHI_CullMode cull_mode = value < 1.0f ? RHI_CullMode::None : RHI_CullMode::Back;
                m_properties[static_cast<uint32_t>(MaterialProperty::CullMode)] = static_cast<float>(cull_mode);
            }
        }

        m_properties[static_cast<uint32_t>(property_type)] = value;
        bump_revision();

        // A caller can still adjust a baked fallback between SetPackedSources
        // and the first upload. Do not publish those bytes under the old key.
        const bool default_changed = m_resource_state == ResourceState::Max &&
            (property_type == MaterialProperty::Roughness || property_type == MaterialProperty::Metalness);
        if (property_type == MaterialProperty::Gltf || property_type == MaterialProperty::IsTerrain || default_changed)
        {
            bool prepare = false;
            {
                lock_guard<recursive_mutex> lock(m_mutex);
                for (uint8_t slot = 0; slot < slots_per_texture; ++slot)
                {
                    if (default_changed)
                    {
                        if (m_setting_packed_sources) continue;
                        auto* packed = GetTexture(MaterialTextureType::Packed, slot);
                        if (!m_packed_cache_keys[slot] && (!packed || !(packed->GetFlags() & RHI_Texture_PackedCache))) continue;
                        const auto channel = property_type == MaterialProperty::Roughness ? MaterialTextureType::Roughness : MaterialTextureType::Metalness;
                        if (GetTexture(channel, slot)) continue;
                        array<bool, 4> present = {};
                        for (size_t i = 0; i < present.size(); ++i)
                            present[i] = GetTexture(texture_processing::packed_types[i], slot) != nullptr;
                        if (texture_processing::packed_layout(*this, slot, present).format != RHI_Format::BC3_Unorm) continue;
                    }
                    if (none_of(texture_processing::packed_types.begin(), texture_processing::packed_types.end(),
                        [&](MaterialTextureType type) { return GetTexture(type, slot) != nullptr; })) continue;
                    m_packed_from_disk[slot]  = false;
                    m_packed_cache_keys[slot] = 0;
                    m_needs_repack = true;
                }
                prepare = m_needs_repack && m_resource_state == ResourceState::PreparedForGpu;
            }
            if (prepare) PrepareForGpu();
        }

        // save on change
        if (save)
        {
            SaveEdit();
        }
    }

    void Material::SetColorInternal(const Color& color, bool save)
    {
        SetPropertyInternal(MaterialProperty::ColorR, color.r, false);
        SetPropertyInternal(MaterialProperty::ColorG, color.g, false);
        SetPropertyInternal(MaterialProperty::ColorB, color.b, false);
        SetPropertyInternal(MaterialProperty::ColorA, color.a, false);

        if (save)
        {
            SaveEdit();
        }
    }

    void Material::ResetPresetProperties(bool save)
    {
        SetPropertyInternal(MaterialProperty::ColorA,               1.0f, false);
        SetPropertyInternal(MaterialProperty::Roughness,            1.0f, false);
        SetPropertyInternal(MaterialProperty::Metalness,            0.0f, false);
        SetPropertyInternal(MaterialProperty::Normal,               0.0f, false);
        SetPropertyInternal(MaterialProperty::Height,               0.0f, false);
        SetPropertyInternal(MaterialProperty::Clearcoat,            0.0f, false);
        SetPropertyInternal(MaterialProperty::Clearcoat_Roughness,  0.0f, false);
        SetPropertyInternal(MaterialProperty::Anisotropic,          0.0f, false);
        SetPropertyInternal(MaterialProperty::AnisotropicRotation,  0.0f, false);
        SetPropertyInternal(MaterialProperty::Sheen,                0.0f, false);
        SetPropertyInternal(MaterialProperty::SheenColorR,          0.0f, false);
        SetPropertyInternal(MaterialProperty::SheenColorG,          0.0f, false);
        SetPropertyInternal(MaterialProperty::SheenColorB,          0.0f, false);
        SetPropertyInternal(MaterialProperty::SheenRoughness,       0.0f, false);
        SetPropertyInternal(MaterialProperty::SubsurfaceScattering, 0.0f, false);
        SetPropertyInternal(MaterialProperty::SubsurfaceRadius,     0.0f, false);
        SetPropertyInternal(MaterialProperty::SubsurfaceColorR,     1.0f, false);
        SetPropertyInternal(MaterialProperty::SubsurfaceColorG,     0.35f, false);
        SetPropertyInternal(MaterialProperty::SubsurfaceColorB,     0.18f, false);
        SetPropertyInternal(MaterialProperty::FlakeStrength,        0.0f, false);
        SetPropertyInternal(MaterialProperty::FlakeScale,           12000.0f, false);
        SetPropertyInternal(MaterialProperty::PearlStrength,        0.0f, false);
        SetPropertyInternal(MaterialProperty::PearlColorR,          1.0f, false);
        SetPropertyInternal(MaterialProperty::PearlColorG,          1.0f, false);
        SetPropertyInternal(MaterialProperty::PearlColorB,          1.0f, false);
        SetPropertyInternal(MaterialProperty::CoatTintR,            1.0f, false);
        SetPropertyInternal(MaterialProperty::CoatTintG,            1.0f, false);
        SetPropertyInternal(MaterialProperty::CoatTintB,            1.0f, false);
        SetPropertyInternal(MaterialProperty::CoatTintStrength,     0.0f, false);
        SetPropertyInternal(MaterialProperty::Iridescence,          0.0f, false);
        SetPropertyInternal(MaterialProperty::IridescenceThickness, 400.0f, false);
        SetPropertyInternal(MaterialProperty::Ior,                  EnumToIor(MaterialIor::Glass), false);
        SetPropertyInternal(MaterialProperty::Absorption,           0.0f, false);
        SetPropertyInternal(MaterialProperty::Thickness,            0.0f, false);
        SetPropertyInternal(MaterialProperty::ThinWalled,           1.0f, false);
        SetPropertyInternal(MaterialProperty::PaintPreset,          0.0f, false);
        SetPropertyInternal(MaterialProperty::SurfacePreset,        0.0f, false);
        SetPropertyInternal(MaterialProperty::EmissiveFromAlbedo,   0.0f, false);

        if (save)
        {
            SaveEdit();
        }
    }

    void Material::SetProperty(const MaterialProperty property_type, float value)
    {
        // Mesh dimensions are derived when a render binds this material (and again
        // when the renderer resolves it). Shared materials can change dimensions
        // thousands of times during a load; none of those updates is an asset edit.
        const bool derived = property_type == MaterialProperty::WorldWidth ||
                             property_type == MaterialProperty::WorldHeight;
        SetPropertyInternal(property_type, value, !derived);
    }

    void Material::SetColor(const Color& color)
    {
        SetColorInternal(color, true);
    }

    bool Material::IsTessellated() const
    {
        return GetProperty(MaterialProperty::Tessellation) > 0.0f && RHI_Device::Caps().tessellation;
    }

    bool Material::UsesAlphaMask()
    {
        // Skid marks use texture alpha for multiplication, clipping would punch holes in the ribbon.
        if (GetProperty(MaterialProperty::IsSkidMark) != 0.0f || GetProperty(MaterialProperty::AlphaCutoff) <= 0.0f)
            return false;

        const RHI_Texture* color = GetTexture(MaterialTextureType::Color);
        return (color && color->IsSemiTransparent()) || HasTextureOfType(MaterialTextureType::AlphaMask);
    }

    bool Material::IsAlphaTested()
    {
        if (!UsesAlphaMask())
            return false;

        // Only a regular opaque surface with every sample above the cutoff
        // can skip the test. Hair and foliage also use alpha for coverage.
        const RHI_Texture* color = GetTexture(MaterialTextureType::Color);
        if (!color || color->GetAlphaLowerBound() <= GetProperty(MaterialProperty::AlphaCutoff) ||
            HasTextureOfType(MaterialTextureType::AlphaMask))
            return true;

        for (uint8_t slot = 1; slot < slots_per_texture; ++slot)
        {
            if (GetTexture(MaterialTextureType::Color, slot))
                return true;
        }

        return IsTransparent() ||
            GetProperty(MaterialProperty::AlphaBlend) != 0.0f ||
            GetProperty(MaterialProperty::IsHair) != 0.0f ||
            GetProperty(MaterialProperty::IsFoliage) != 0.0f ||
            GetProperty(MaterialProperty::IsGrassBlade) != 0.0f ||
            GetProperty(MaterialProperty::IsFlower) != 0.0f ||
            GetProperty(MaterialProperty::IsTerrain) != 0.0f;
    }

    float Material::EnumToIor(const MaterialIor ior)
    {
        switch (ior)
        {
            case MaterialIor::Air:      return 1.0f;
            case MaterialIor::Water:    return 1.33f;
            case MaterialIor::Eyes:     return 1.38f;
            case MaterialIor::Glass:    return 1.52f;
            case MaterialIor::Sapphire: return 1.76f;
            case MaterialIor::Diamond:  return 2.42f;
            default:                    return 1.0f;
        }
    }

    MaterialIor Material::IorToEnum(const float ior)
    {
        const float epsilon = 0.001f;

        if (abs(ior - 1.0f)  < epsilon)
            return MaterialIor::Air;
        if (abs(ior - 1.33f) < epsilon)
            return MaterialIor::Water;
        if (abs(ior - 1.38f) < epsilon)
            return MaterialIor::Eyes;
        if (abs(ior - 1.52f) < epsilon)
            return MaterialIor::Glass;
        if (abs(ior - 1.76f) < epsilon)
            return MaterialIor::Sapphire;
        if (abs(ior - 2.42f) < epsilon)
            return MaterialIor::Diamond;

        return MaterialIor::Air;
    }

    bool Material::IsPackableTextureType(MaterialTextureType type) const
    {
        // these texture types contribute to the packed texture (occlusion, roughness, metalness, height)
        // or affect color packing (alpha mask into color alpha)
        switch (type)
        {
            case MaterialTextureType::Color:
            case MaterialTextureType::Roughness:
            case MaterialTextureType::Metalness:
            case MaterialTextureType::Occlusion:
            case MaterialTextureType::Height:
            case MaterialTextureType::AlphaMask:
                return true;
            default:
                return false;
        }
    }

    void Material::ClearPackedTextures()
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        // clear only packed texture slots - these are cached in ResourceCache and become
        // dangling pointers when ResourceCache::Shutdown() is called
        uint32_t packed_base_index = static_cast<uint32_t>(MaterialTextureType::Packed) * slots_per_texture;
        for (uint32_t slot = 0; slot < slots_per_texture; ++slot)
        {
            m_textures[packed_base_index + slot] = nullptr;
            m_texture_owners[packed_base_index + slot].reset();
        }
    }
}
