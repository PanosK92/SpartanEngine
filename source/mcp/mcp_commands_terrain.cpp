/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "../core/progress_tracker.h"
#include "../core/thread_pool.h"
#include "../geometry/mesh.h"
#include "../world/components/terrain.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/world_helpers.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>
//==============================================

// the heightfield, its scatter and surface layers, and the sculpt brush
namespace spartan::mcp_terrain
{
    using namespace mcp_common;

    namespace
    {
        // recompiles shaders whose source files (or includes) differ from what they were compiled from,
        // the same path the shader editor uses, pipelines pick the new modules up through the shader hash

        Terrain* find_terrain_from_request(const McpRequest& request, std::string& error)
        {
            if (get_argument(request, "id"))
            {
                Entity* entity = get_entity_from_request(request, error);
                if (entity == nullptr)
                {
                    return nullptr;
                }
                Terrain* terrain = entity->GetComponent<Terrain>();
                if (terrain == nullptr)
                {
                    error = "entity has no terrain component";
                }
                return terrain;
            }

            Terrain* found = nullptr;
            for (Entity* entity : World::GetEntities())
            {
                Terrain* terrain = entity ? entity->GetComponent<Terrain>() : nullptr;
                if (terrain == nullptr)
                {
                    continue;
                }
                if (found != nullptr)
                {
                    error = "the world has more than one terrain, pass id";
                    return nullptr;
                }
                found = terrain;
            }
            if (found == nullptr)
            {
                error = "the world has no terrain";
            }
            return found;
        }

        // pugi writes every attribute as text, hand numbers and booleans back as json values
        std::string xml_attribute_to_json(const pugi::xml_attribute& attribute)
        {
            const std::string value = attribute.as_string();
            if (value == "true" || value == "false")
            {
                return value;
            }
            char* end = nullptr;
            const double number = std::strtod(value.c_str(), &end);
            if (!value.empty() && end == value.c_str() + value.size() && std::isfinite(number))
            {
                return value;
            }
            return json_string(value);
        }

        std::string scatter_layer_json(const TerrainScatterLayer& layer, uint32_t index)
        {
            pugi::xml_document document;
            pugi::xml_node node = document.append_child("layer");
            Terrain::SaveScatterLayer(node, layer);

            std::string json = "{\"index\":" + std::to_string(index);
            json += ",\"instance_count\":" + std::to_string(layer.instance_count);
            json += ",\"coverage\":" + json_number(layer.coverage);
            json += ",\"attributes\":{";
            bool first = true;
            for (const pugi::xml_attribute& attribute : node.attributes())
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(attribute.name()) + ":" + xml_attribute_to_json(attribute);
            }
            json += "}}";
            return json;
        }

        std::atomic<bool> terrain_rescatter_running = false;

        std::string command_terrain_scatter_get(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            std::string json = "{\"ok\":true";
            json += ",\"terrain_id\":" + json_string(std::to_string(terrain->GetEntity()->GetObjectId()));
            json += ",\"mesh_rescatter_running\":" + json_bool(terrain_rescatter_running.load());
            json += ",\"kinds\":{\"0\":\"mesh\",\"1\":\"grass\",\"2\":\"detail\"}";
            json += ",\"layers\":[";
            const auto& layers = terrain->GetScatterLayers();
            for (uint32_t i = 0; i < layers.size(); i++)
            {
                if (i != 0)
                {
                    json += ",";
                }
                json += scatter_layer_json(layers[i], i);
            }
            json += "]}";
            return json;
        }

        std::string command_terrain_scatter_set(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("terrain scatter edits require edit mode");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            auto& layers = terrain->GetScatterLayers();
            const std::optional<std::string> layer_arg = get_argument(request, "layer");
            if (!layer_arg)
            {
                return json_error("missing layer, pass a slot index or layer name");
            }
            uint32_t index = terrain_scatter_max;
            uint64_t parsed_index = 0;
            if (parse_uint64(*layer_arg, parsed_index))
            {
                index = parsed_index < terrain_scatter_max ? static_cast<uint32_t>(parsed_index) : terrain_scatter_max;
            }
            else
            {
                for (uint32_t i = 0; i < layers.size(); i++)
                {
                    if (layers[i].name == *layer_arg)
                    {
                        index = i;
                        break;
                    }
                }
            }
            if (index >= terrain_scatter_max)
            {
                return json_error("no scatter layer matches '" + *layer_arg + "', call terrain_scatter_get for names and indices");
            }

            uint64_t count = 0;
            const std::optional<std::string> count_arg = get_argument(request, "count");
            if (!count_arg || !parse_uint64(*count_arg, count) || count == 0 || count > 96)
            {
                return json_error("count must be between 1 and 96");
            }

            pugi::xml_document document;
            pugi::xml_node node = document.append_child("layer");
            Terrain::SaveScatterLayer(node, layers[index]);
            for (uint64_t i = 0; i < count; i++)
            {
                const std::optional<std::string> name  = get_argument(request, "attribute_" + std::to_string(i));
                const std::optional<std::string> value = get_argument(request, "value_" + std::to_string(i));
                if (!name || !value)
                {
                    return json_error("missing attribute or value at index " + std::to_string(i));
                }
                pugi::xml_attribute attribute = node.attribute(name->c_str());
                if (!attribute)
                {
                    return json_error("unknown scatter attribute '" + *name + "', call terrain_scatter_get for the attribute names");
                }
                attribute.set_value(value->c_str());
            }

            const TerrainScatterKind kind_before = layers[index].kind;
            TerrainScatterLayer updated          = layers[index];
            Terrain::LoadScatterLayer(node, updated, index);
            layers[index] = updated;

            // gpu layers own no entities, pushing their params is instant; mesh layers have to be placed again
            std::string rescatter = "none";
            bool rescatter_requested = true;
            if (const std::optional<std::string> rescatter_arg = get_argument(request, "rescatter"))
            {
                if (!parse_bool(*rescatter_arg, rescatter_requested))
                {
                    return json_error("rescatter must be true or false");
                }
            }
            const bool gpu_touched  = kind_before != TerrainScatterKind::Mesh || updated.kind != TerrainScatterKind::Mesh;
            const bool mesh_touched = kind_before == TerrainScatterKind::Mesh || updated.kind == TerrainScatterKind::Mesh;
            if (rescatter_requested && gpu_touched)
            {
                WorldHelpers::RefreshTerrainGpuScatter(terrain);
                rescatter = "gpu_refreshed";
            }
            if (rescatter_requested && mesh_touched)
            {
                bool expected = false;
                if (terrain_rescatter_running.compare_exchange_strong(expected, true))
                {
                    ThreadPool::AddTask([terrain]()
                    {
                        WorldHelpers::PopulateTerrainBiomeProps(terrain);
                        terrain_rescatter_running.store(false);
                    });
                    rescatter = gpu_touched ? "gpu_refreshed_and_mesh_rescatter_started" : "mesh_rescatter_started";
                }
                else
                {
                    rescatter = "mesh_rescatter_busy, call again with rescatter true once terrain_scatter_get shows mesh_rescatter_running false";
                }
            }

            std::string json = "{\"ok\":true";
            json += ",\"rescatter\":" + json_string(rescatter);
            json += ",\"note\":" + json_string("mesh rescatter runs in the background and re-rolls every mesh layer; world_save persists the layers with the world");
            json += ",\"layer\":" + scatter_layer_json(layers[index], index);
            json += "}";
            return json;
        }

        std::string terrain_state_json(Terrain* terrain)
        {
            const float size_x = static_cast<float>((terrain->GetWidth() > 0 ? terrain->GetWidth() - 1 : 0) * terrain->GetScale());
            const float size_z = static_cast<float>((terrain->GetHeight() > 0 ? terrain->GetHeight() - 1 : 0) * terrain->GetScale());

            std::string json = "\"terrain_id\":" + json_string(std::to_string(terrain->GetEntity()->GetObjectId()));
            json += ",\"has_heightfield\":" + json_bool(terrain->HasHeightfield());
            json += ",\"generating\":" + json_bool(terrain->IsGenerating());
            json += ",\"samples\":[" + std::to_string(terrain->GetWidth()) + "," + std::to_string(terrain->GetHeight()) + "]";
            json += ",\"scale\":" + std::to_string(terrain->GetScale());
            json += ",\"density\":" + std::to_string(terrain->GetDensity());
            json += ",\"tile_count\":" + std::to_string(terrain->GetTileCountAxis());
            json += ",\"size_m\":[" + json_number(size_x) + "," + json_number(size_z) + "]";
            json += ",\"sea_level\":" + json_number(terrain->GetSeaLevel());
            json += ",\"sculpt_tiles\":" + std::to_string(terrain->GetSculptLayer().GetTileCount());
            json += ",\"spawn_props\":" + json_bool(terrain->GetSpawnBiomeProps());
            return json;
        }

        // the same flat start the terrain panel offers, sized in one call
        std::string command_terrain_create(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("terrain edits require edit mode");
            }

            auto read_uint = [&request](const char* name, uint64_t min_value, uint64_t max_value, uint64_t& value, std::string& error)
            {
                const std::optional<std::string> arg = get_argument(request, name);
                if (!arg)
                {
                    return false;
                }
                if (!parse_uint64(*arg, value) || value < min_value || value > max_value)
                {
                    error = std::string(name) + " must be between " + std::to_string(min_value) + " and " + std::to_string(max_value);
                }
                return true;
            };

            std::string error;
            uint64_t resolution = 128;
            uint64_t scale      = 0;
            uint64_t density    = 0;
            uint64_t tile_count = 0;
            read_uint("resolution", 2, 4096, resolution, error);
            const bool has_scale   = read_uint("scale", 1, 1000, scale, error);
            const bool has_density = read_uint("density", 1, 16, density, error);
            const bool has_tiles   = read_uint("tile_count", 1, 64, tile_count, error);
            if (!error.empty())
            {
                return json_error(error);
            }

            bool replace = false;
            if (const std::optional<std::string> arg = get_argument(request, "replace"))
            {
                if (!parse_bool(*arg, replace))
                {
                    return json_error("replace must be true or false");
                }
            }

            Terrain* terrain = nullptr;
            for (Entity* entity : World::GetEntities())
            {
                if (entity && entity->GetComponent<Terrain>())
                {
                    terrain = entity->GetComponent<Terrain>();
                    break;
                }
            }

            if (terrain && !replace)
            {
                return json_error("the world already has a terrain, pass replace true to start it over as a flat grid, this drops its sculpt layer");
            }
            if (terrain && terrain->IsGenerating())
            {
                return json_error("the terrain is generating, try again when it finishes");
            }

            if (!terrain)
            {
                Entity* entity = World::CreateEntity();
                entity->SetObjectName(get_argument(request, "name").value_or("Terrain"));
                terrain = entity->AddComponent<Terrain>();
                if (!terrain)
                {
                    return json_error("failed to add the terrain component");
                }
            }
            else
            {
                terrain->ClearSculptLayer();
            }

            if (has_scale)
            {
                terrain->SetScale(static_cast<uint32_t>(scale));
            }
            if (has_density)
            {
                terrain->SetDensity(static_cast<uint32_t>(density));
            }
            if (has_tiles)
            {
                terrain->SetTileCountAxis(static_cast<uint32_t>(tile_count));
            }
            if (const std::optional<std::string> arg = get_argument(request, "spawn_props"))
            {
                bool spawn_props = true;
                if (!parse_bool(*arg, spawn_props))
                {
                    return json_error("spawn_props must be true or false");
                }
                terrain->SetSpawnBiomeProps(spawn_props);
            }
            if (const std::optional<std::string> arg = get_argument(request, "sea_level"))
            {
                float sea_level = 0.0f;
                if (!parse_float(*arg, sea_level))
                {
                    return json_error("invalid sea_level");
                }
                terrain->SetSeaLevel(sea_level);
            }

            // the first surface loads every scatter mesh, far longer than a bridge call may block the frame
            const uint32_t samples = static_cast<uint32_t>(resolution);
            ThreadPool::AddTask([terrain, samples]()
            {
                terrain->CreateFlat(samples, samples);
            });

            std::string json = "{\"ok\":true,\"started\":true";
            json += ",\"note\":" + json_string("the surface builds in the background, poll terrain_get until has_heightfield is true and generating is false");
            json += ",\"terrain_id\":" + json_string(std::to_string(terrain->GetEntity()->GetObjectId())) + "}";
            return json;
        }

        std::string command_terrain_get(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            return "{\"ok\":true," + terrain_state_json(terrain) + "}";
        }

        // must match TerrainDebugView in terrain_layer.h
        const char* const terrain_debug_view_names[] =
        {
            "off", "weights", "dominant_layer", "curvature", "flow", "occlusion", "insolation", "deposition", "wear", "talus", "wetness"
        };

        std::string layer_rule_json(Terrain* terrain, uint32_t index)
        {
            pugi::xml_document document;
            pugi::xml_node node = document.append_child("layer");
            Terrain::SaveLayerRule(node, terrain->GetLayerRules()[index]);

            std::string json = "{\"index\":" + std::to_string(index);
            json += ",\"enabled\":" + json_bool(terrain->IsLayerEnabled(index));
            json += ",\"attributes\":{";
            bool first = true;
            for (const pugi::xml_attribute& attribute : node.attributes())
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(attribute.name()) + ":" + xml_attribute_to_json(attribute);
            }
            json += "}}";
            return json;
        }

        std::string terrain_surface_state_json(Terrain* terrain)
        {
            const uint32_t view = std::min(static_cast<uint32_t>(terrain->GetDebugView()), static_cast<uint32_t>(TerrainDebugView::Max) - 1u);

            std::string json = "\"terrain_id\":" + json_string(std::to_string(terrain->GetEntity()->GetObjectId()));
            json += ",\"debug_view\":" + json_string(terrain_debug_view_names[view]);
            json += ",\"layer_quality\":" + std::to_string(terrain->GetLayerQuality());
            json += ",\"snow_amount\":" + json_number(terrain->GetSnowAmount());
            json += ",\"wetness\":" + json_number(terrain->GetWetness());
            json += ",\"blend_height\":" + json_number(terrain->GetBlendHeight());
            return json;
        }

        std::string command_terrain_layers_get(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            std::string json = "{\"ok\":true," + terrain_surface_state_json(terrain);
            json += ",\"flag_bits\":{\"biplanar\":1,\"snow\":4,\"below_sea\":8,\"woodland\":64,\"open\":128}";
            json += ",\"layers\":[";
            for (uint32_t i = 0; i < terrain_layer_max; i++)
            {
                if (i != 0)
                {
                    json += ",";
                }
                json += layer_rule_json(terrain, i);
            }
            json += "]}";
            return json;
        }

        // layer picks one rule to edit through its world file attributes, the terrain wide look values and the
        // debug view ride along as plain arguments, either half is optional
        std::string command_terrain_layers_set(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> layer_arg = get_argument(request, "layer");
            const std::optional<std::string> view_arg  = get_argument(request, "debug_view");
            const bool edits_state = layer_arg || get_argument(request, "layer_quality") || get_argument(request, "snow_amount") ||
                                     get_argument(request, "wetness") || get_argument(request, "blend_height");
            if (edits_state && !is_edit_mode())
            {
                return json_error("terrain layer edits require edit mode, only debug_view works outside it");
            }

            bool reload_materials = false;
            uint32_t index        = terrain_layer_max;
            if (layer_arg)
            {
                auto& rules           = terrain->GetLayerRules();
                uint64_t parsed_index = 0;
                if (parse_uint64(*layer_arg, parsed_index))
                {
                    index = parsed_index < terrain_layer_max ? static_cast<uint32_t>(parsed_index) : terrain_layer_max;
                }
                else
                {
                    for (uint32_t i = 0; i < terrain_layer_max; i++)
                    {
                        if (rules[i].name == *layer_arg)
                        {
                            index = i;
                            break;
                        }
                    }
                }
                if (index >= terrain_layer_max)
                {
                    return json_error("no surface layer matches '" + *layer_arg + "', call terrain_layers_get for names and indices");
                }

                uint64_t count = 0;
                const std::optional<std::string> count_arg = get_argument(request, "count");
                if (!count_arg || !parse_uint64(*count_arg, count) || count == 0 || count > 32)
                {
                    return json_error("count must be between 1 and 32");
                }

                pugi::xml_document document;
                pugi::xml_node node = document.append_child("layer");
                Terrain::SaveLayerRule(node, rules[index]);
                for (uint64_t i = 0; i < count; i++)
                {
                    const std::optional<std::string> name  = get_argument(request, "attribute_" + std::to_string(i));
                    const std::optional<std::string> value = get_argument(request, "value_" + std::to_string(i));
                    if (!name || !value)
                    {
                        return json_error("missing attribute or value at index " + std::to_string(i));
                    }
                    pugi::xml_attribute attribute = node.attribute(name->c_str());
                    if (!attribute)
                    {
                        return json_error("unknown layer attribute '" + *name + "', call terrain_layers_get for the attribute names");
                    }
                    attribute.set_value(value->c_str());
                }

                TerrainLayerRule updated = rules[index];
                Terrain::LoadLayerRule(node, updated);
                reload_materials = updated.name != rules[index].name;
                rules[index]     = updated;
            }

            auto read_float = [&request, &error](const char* name, float& value) -> bool
            {
                const std::optional<std::string> arg = get_argument(request, name);
                if (!arg)
                {
                    return false;
                }
                if (!parse_float(*arg, value))
                {
                    error = std::string("invalid ") + name;
                    return false;
                }
                return true;
            };
            float value = 0.0f;
            if (read_float("snow_amount", value))
            {
                terrain->SetSnowAmount(std::clamp(value, 0.0f, 4.0f));
            }
            if (read_float("wetness", value))
            {
                terrain->SetWetness(std::clamp(value, 0.0f, 1.0f));
            }
            if (read_float("blend_height", value))
            {
                terrain->SetBlendHeight(std::clamp(value, 0.0f, 10.0f));
            }
            if (!error.empty())
            {
                return json_error(error);
            }
            if (const std::optional<std::string> quality_arg = get_argument(request, "layer_quality"))
            {
                uint64_t quality = 0;
                if (!parse_uint64(*quality_arg, quality) || quality < 1 || quality > 4)
                {
                    return json_error("layer_quality must be between 1 and 4");
                }
                terrain->SetLayerQuality(static_cast<uint32_t>(quality));
            }

            if (view_arg)
            {
                const uint32_t view_count = static_cast<uint32_t>(TerrainDebugView::Max);
                uint32_t view             = view_count;
                uint64_t parsed_view      = 0;
                const std::string wanted  = to_lower_copy(*view_arg);
                if (parse_uint64(wanted, parsed_view))
                {
                    view = parsed_view < view_count ? static_cast<uint32_t>(parsed_view) : view_count;
                }
                else
                {
                    for (uint32_t i = 0; i < view_count; i++)
                    {
                        if (wanted == terrain_debug_view_names[i])
                        {
                            view = i;
                            break;
                        }
                    }
                }
                if (view >= view_count)
                {
                    return json_error("debug_view must be off, weights, dominant_layer, curvature, flow, occlusion, insolation, deposition, wear, talus or wetness");
                }
                terrain->SetDebugView(static_cast<TerrainDebugView>(view));
            }

            // a renamed rule points at another folder, everything else is a rule value the shader reads this frame
            if (reload_materials)
            {
                terrain->RefreshLayers();
            }
            else
            {
                terrain->PushToRenderer();
            }

            std::string json = "{\"ok\":true," + terrain_surface_state_json(terrain);
            json += ",\"note\":" + json_string("the surface reacts this frame, scattered props keep their old placement until the next scatter; world_save persists the rules, the debug view is never saved");
            if (index < terrain_layer_max)
            {
                json += ",\"layer\":" + layer_rule_json(terrain, index);
            }
            json += "}";
            return json;
        }

        // what the baked analysis and the layer rules say about a point, the cpu mirror of what the surface shader picks
        std::string command_terrain_surface_sample(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }

            std::vector<float> points;
            const std::optional<std::string> points_arg = get_argument(request, "points");
            if (!points_arg || !parse_float_array(*points_arg, points, 512) || points.empty() || points.size() % 2 != 0)
            {
                return json_error("points must be a flat world space x,z list, e.g. 0,0,10,5");
            }

            const auto& rules = terrain->GetLayerRules();
            std::string json  = "{\"ok\":true,\"terrain_id\":" + json_string(std::to_string(terrain->GetEntity()->GetObjectId()));
            json += ",\"sea_level\":" + json_number(terrain->ResolveSeaLevelWorld());
            json += ",\"samples\":[";
            for (size_t i = 0; i + 1 < points.size(); i += 2)
            {
                json += i == 0 ? "{" : ",{";
                json += "\"x\":" + json_number(points[i]) + ",\"z\":" + json_number(points[i + 1]);

                float height = 0.0f;
                TerrainSurfaceSample sample;
                const bool on_terrain = terrain->SampleHeight(points[i], points[i + 1], height) && terrain->SampleSurface(points[i], points[i + 1], sample);
                json += ",\"on_terrain\":" + json_bool(on_terrain);
                if (on_terrain)
                {
                    const uint32_t dominant = std::min(sample.dominant_layer, terrain_layer_max - 1u);
                    json += ",\"height\":" + json_number(height);
                    json += ",\"dominant_layer\":" + std::to_string(dominant);
                    json += ",\"dominant_name\":" + json_string(rules[dominant].name);
                    json += ",\"curvature\":" + json_number(sample.curvature);
                    json += ",\"flow\":" + json_number(sample.flow);
                    json += ",\"occlusion\":" + json_number(sample.occlusion);
                    json += ",\"deposition\":" + json_number(sample.deposition);
                    json += ",\"wear\":" + json_number(sample.wear);
                    json += ",\"insolation\":" + json_number(sample.insolation);
                    json += ",\"talus\":" + json_number(sample.talus);
                    json += ",\"woodland\":" + json_number(sample.woodland);
                    json += ",\"mask_grass\":" + json_number(sample.mask_grass);
                    json += ",\"mask_trees\":" + json_number(sample.mask_trees);
                    json += ",\"mask_rocks\":" + json_number(sample.mask_rocks);
                }
                json += "}";
            }
            json += "]}";
            return json;
        }

        // brush dabs through the path the terrain panel paints with, so the strokes land in the sculpt layer
        std::string command_terrain_sculpt(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("terrain edits require edit mode");
            }

            std::string error;
            Terrain* terrain = find_terrain_from_request(request, error);
            if (terrain == nullptr)
            {
                return json_error(error);
            }
            if (!terrain->HasHeightfield())
            {
                return json_error("the terrain has no surface yet, call terrain_create or generate it first");
            }

            TerrainBrush brush;
            const std::string mode = to_lower_copy(get_argument(request, "mode").value_or("raise"));
            if (mode == "raise")
            {
                brush.mode = TerrainBrushMode::Raise;
            }
            else if (mode == "lower")
            {
                brush.mode = TerrainBrushMode::Lower;
            }
            else if (mode == "smooth")
            {
                brush.mode = TerrainBrushMode::Smooth;
            }
            else if (mode == "flatten")
            {
                brush.mode = TerrainBrushMode::Flatten;
            }
            else if (mode == "terrace")
            {
                brush.mode = TerrainBrushMode::Terrace;
            }
            else if (mode == "noise")
                brush.mode = TerrainBrushMode::Noise;
            else if (mode == "restore")
                brush.mode = TerrainBrushMode::Restore;
            else if (mode != "paint" && mode != "erase")
            {
                return json_error("mode must be raise, lower, smooth, flatten, terrace, noise, restore, paint or erase");
            }

            const std::string tip = to_lower_copy(get_argument(request, "tip").value_or("round"));
            if (tip == "ring") brush.tip = TerrainBrushTip::Ring;
            else if (tip == "ridge") brush.tip = TerrainBrushTip::Ridge;
            else if (tip != "round") return json_error("tip must be round, ring or ridge");

            if (const auto path = get_argument(request, "stamp"); path && !brush.LoadStamp(*path))
                return json_error("unable to read stamp image");
            uint64_t layer = 0;
            const bool painting = mode == "paint" || mode == "erase";
            if (painting && (!parse_uint64(get_argument(request, "layer").value_or(""), layer) ||
                layer >= terrain_layer_max || !terrain->IsLayerEnabled(static_cast<uint32_t>(layer))))
                return json_error("paint and erase require an enabled layer index");
            float opacity = 1.0f;

            auto read_float = [&request, &error](const char* name, float& value)
            {
                const std::optional<std::string> arg = get_argument(request, name);
                if (arg && !parse_float(*arg, value))
                {
                    error = std::string("invalid ") + name;
                }
            };
            read_float("radius", brush.radius);
            read_float("amount", brush.strength);
            read_float("falloff", brush.falloff);
            read_float("target_height", brush.target_height);
            read_float("feature_size", brush.noise_scale);
            read_float("step_height", brush.terrace_step);
            read_float("rotation", brush.rotation);
            read_float("opacity", opacity);
            if (!error.empty())
            {
                return json_error(error);
            }
            if (brush.radius <= 0.0f)
            {
                return json_error("radius must be above 0");
            }
            brush.falloff = std::clamp(brush.falloff, 0.0f, 1.0f);

            uint64_t repeat = 1;
            if (const std::optional<std::string> arg = get_argument(request, "repeat"))
            {
                if (!parse_uint64(*arg, repeat) || repeat == 0 || repeat > 256)
                {
                    return json_error("repeat must be between 1 and 256");
                }
            }

            std::vector<float> points;
            const std::optional<std::string> points_arg = get_argument(request, "points");
            if (!points_arg || !parse_float_array(*points_arg, points, 4096) || points.size() % 2 != 0)
            {
                return json_error("points must be a flat world space x,z list, e.g. 0,0,10,5");
            }

            uint32_t applied = 0;
            for (uint64_t pass = 0; pass < repeat; pass++)
            {
                for (size_t i = 0; i + 1 < points.size(); i += 2)
                {
                    float height = 0.0f;
                    if (!terrain->SampleHeight(points[i], points[i + 1], height))
                    {
                        continue;
                    }
                    const math::Vector3 center(points[i], height, points[i + 1]);
                    if (painting)
                        terrain->PaintLayer(static_cast<uint32_t>(layer), center, brush, opacity, mode == "erase");
                    else
                        terrain->ApplyBrush(center, brush);
                    applied++;
                }
            }

            if (painting)
            {
                terrain->FinishLayerPaint(static_cast<uint32_t>(layer));
            }
            else
            {
                terrain->FlushHeightEdits(true);
                terrain->FlushPendingProps();
            }

            std::string json = "{\"ok\":true,\"dabs\":" + std::to_string(applied);
            json += ",\"heights\":[";
            for (size_t i = 0; i + 1 < points.size(); i += 2)
            {
                float height = 0.0f;
                terrain->SampleHeight(points[i], points[i + 1], height);
                json += (i == 0 ? "" : ",") + json_number(height);
            }
            json += "]," + terrain_state_json(terrain) + "}";
            return json;
        }
    }

    void Register()
    {
        RegisterMcpCommand("terrain_scatter_get", command_terrain_scatter_get);
        RegisterMcpCommand("terrain_scatter_set", command_terrain_scatter_set);
        RegisterMcpCommand("terrain_create", command_terrain_create);
        RegisterMcpCommand("terrain_get", command_terrain_get);
        RegisterMcpCommand("terrain_layers_get", command_terrain_layers_get);
        RegisterMcpCommand("terrain_layers_set", command_terrain_layers_set);
        RegisterMcpCommand("terrain_surface_sample", command_terrain_surface_sample);
        RegisterMcpCommand("terrain_sculpt", command_terrain_sculpt);
    }
}
