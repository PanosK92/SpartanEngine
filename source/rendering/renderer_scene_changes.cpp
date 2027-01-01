/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "renderer.h"
#include "renderer_internal.h"
#include "materials/material.h"
#include "../rhi/texture.h"
#include "../world/world.h"
#include "../world/entity.h"
#include "../world/components/light.h"
#include "../world/components/render.h"
#include "../memory/frame_allocator.h"
#include <unordered_set>
#include <utility>
using namespace std;
using namespace spartan::math;
namespace spartan
{
    namespace
    {
        bool materials_invalidated = true, lights_invalidated = true;
        uint32_t last_global_revision = 0;
        uint64_t resource_poll_frame = 0;
        // material change tracking - things that change the nature of the material for rendering
        // the stamp is the scan that last saw the material, older entries belong to removed materials
        struct MaterialState
        {
            size_t hash            = 0;
            uint32_t revision      = 0;
            uint64_t stamp         = 0;
            uint64_t last_seen_poll = 0;
        };
        unordered_map<uint64_t, MaterialState> material_state_hashes;
        // filled by the last scan, see GetMaterialsWithChangedValues
        vector<Material*> materials_with_changed_values;

        // light change tracking - things that change the nature of the light for rendering
        struct LightState
        {
            size_t hash    = 0;
            uint64_t stamp = 0;
        };
        unordered_map<uint64_t, LightState> light_state_hashes;
        uint64_t light_scan_stamp = 0;

        // path-tracing light tracking - excludes shadow-map matrices and tolerates sub-0.25 deg RealTimeCycle sun ticks
        struct PathTracingLightState
        {
            size_t hash       = 0;
            Vector3 position  = Vector3::Zero;
            Vector3 forward   = Vector3::Forward;
            float intensity   = 0.0f;
            uint64_t stamp    = 0;
        };
        unordered_map<uint64_t, PathTracingLightState> pt_light_states;
        uint64_t pt_light_scan_stamp = 0;
        bool pt_lights_invalidated = true;

        size_t compute_material_hash(Material* material)
        {
            // texture pointers and resource states, what decides the slots a material and its textures get
            // the revision is tracked next to it, a property edit moves the revision and leaves this alone
            size_t hash = 17;
            hash = (hash * 31) ^ static_cast<size_t>(material->GetResourceState());

            for (const auto* texture : material->GetTextures())
            {
                hash = (hash * 31) ^ reinterpret_cast<size_t>(texture);
                if (texture)
                {
                    hash = (hash * 31) ^ static_cast<size_t>(texture->GetResourceState());
                }
            }
            return hash;
        }

        size_t compute_light_hash(Light* light, Entity* entity)
        {
            size_t hash = 17;

            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().r);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().g);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().b);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().a);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetIntensityRadiometric());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetRange());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAngle());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAreaWidth());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAreaHeight());
            hash = (hash * 31) ^ static_cast<size_t>(light->GetLightType());
            hash = (hash * 31) ^ static_cast<size_t>(light->GetFlags());
            hash = (hash * 31) ^ static_cast<size_t>(entity->GetActive());

            const Vector3& pos = entity->GetPosition();
            hash = (hash * 31) ^ std::hash<float>{}(pos.x);
            hash = (hash * 31) ^ std::hash<float>{}(pos.y);
            hash = (hash * 31) ^ std::hash<float>{}(pos.z);
            const Vector3& fwd = entity->GetForward();
            hash = (hash * 31) ^ std::hash<float>{}(fwd.x);
            hash = (hash * 31) ^ std::hash<float>{}(fwd.y);
            hash = (hash * 31) ^ std::hash<float>{}(fwd.z);

            for (uint32_t i = 0; i < light->GetSliceCount(); i++)
            {
                const Matrix& view_projection = light->GetViewProjectionMatrix(i);
                const float* elements         = view_projection.Data();
                for (uint32_t j = 0; j < 16; j++)
                {
                    hash = (hash * 31) ^ std::hash<float>{}(elements[j]);
                }
            }

            return hash;
        }

        size_t compute_pt_light_props_hash(Light* light, Entity* entity)
        {
            size_t hash = 17;
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().r);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().g);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().b);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetColor().a);
            hash = (hash * 31) ^ std::hash<float>{}(light->GetRange());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAngle());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAreaWidth());
            hash = (hash * 31) ^ std::hash<float>{}(light->GetAreaHeight());
            hash = (hash * 31) ^ static_cast<size_t>(light->GetLightType());
            hash = (hash * 31) ^ static_cast<size_t>(light->GetFlags());
            hash = (hash * 31) ^ static_cast<size_t>(entity->GetActive());
            return hash;
        }

        // cached unique materials currently referenced by World::GetRenderSceneData() so
        // per-frame property changes (e.g. brake lamps) and resource polls avoid scanning all 60k renderables
        vector<Material*> cached_scene_materials;
        // Map element addresses survive rehashing. Only entries outside
        // this list can expire during the eviction sweep.
        vector<MaterialState*> cached_material_states;
        atomic<bool> material_list_dirty{ true };
    }
    void Renderer::InvalidateMaterialList()
    {
        material_list_dirty.store(true, memory_order_release);
    }

    void Renderer::ResetSceneChanges()
    {
        cached_material_states.clear();
        material_state_hashes.clear();
        cached_scene_materials.clear();
        material_list_dirty.store(true, memory_order_release);
        light_state_hashes.clear();
        pt_light_states.clear();
        last_global_revision = 0;
        resource_poll_frame = 0;
        materials_invalidated = lights_invalidated = pt_lights_invalidated = true;
        materials_with_changed_values.clear();
    }

    const vector<Material*>& Renderer::GetMaterialsWithChangedValues()
    {
        return materials_with_changed_values;
    }

    const vector<Material*>& Renderer::GetSceneMaterials()
    {
        return cached_scene_materials;
    }

    bool Renderer::HaveMaterialsChangedThisFrame()
    {
        materials_with_changed_values.clear();

        const uint32_t global_revision = Material::GetGlobalRevision();
        const bool props_changed = global_revision != last_global_revision;
        last_global_revision = global_revision;

        // property/texture pointer edits are covered by the global revision, async resource
        // states still need a periodic poll so bindless updates when gpu prep finishes
        resource_poll_frame++;
        const bool poll_resources = (resource_poll_frame % 8) == 0;
        const bool list_dirty = material_list_dirty.exchange(false, memory_order_acq_rel);
        const bool hashes_empty = material_state_hashes.empty() && !World::GetEntitiesWithRender().empty();
        if (!materials_invalidated && !list_dirty && !props_changed && !poll_resources && !hashes_empty)
        {
            return false;
        }

        bool changed = std::exchange(materials_invalidated, false);
        // an invalidated scene, a new material or a moved texture changes who owns which slot
        bool slots_changed = changed;
        const uint64_t stamp = Material::NewVisitStamp();

        if (list_dirty || changed || hashes_empty || cached_scene_materials.empty())
        {
            cached_scene_materials.clear();
            cached_material_states.clear();
            auto visit_material = [&](Material* material)
            {
                if (!material || !material->Visit(stamp))
                {
                    return;
                }
                cached_scene_materials.push_back(material);
                auto [it, inserted] = material_state_hashes.try_emplace(material->GetObjectId());
                cached_material_states.push_back(&it->second);
                if (inserted)
                {
                    it->second.hash = compute_material_hash(material);
                    it->second.revision = material->GetRevision();
                    slots_changed = true;
                }
                else if (!OwnsMaterialSlot(material))
                {
                    // it left the scene and came back within the grace window, another material took its slot meanwhile
                    slots_changed = true;
                }
            };
            for (const RenderSceneData* data : World::GetRenderSceneData())
            {
                visit_material(data->material);
                if (data->has_decals)
                {
                    for (const auto& decal : data->render->GetDecals())
                    {
                        if (decal.parameters.kind == 2) visit_material(decal.source_material);
                    }
                }
            }
        }

        for (size_t i = 0; i < cached_scene_materials.size(); ++i)
        {
            Material* material = cached_scene_materials[i];
            MaterialState& state = *cached_material_states[i];
            state.stamp = stamp;
            state.last_seen_poll = resource_poll_frame;
            const uint32_t revision = material->GetRevision();
            if (!poll_resources && state.revision == revision)
                continue;
            const size_t current_hash = compute_material_hash(material);
            if (state.hash != current_hash)
            {
                state.hash = current_hash;
                slots_changed = true;
            }
            else if (state.revision != revision)
            {
                changed = true;
                materials_with_changed_values.push_back(material);
            }
            state.revision = revision;
        }

        // keep recently used materials resident for a grace window so transient swaps (flickering emissives, switches)
        // do not evict and re-add slots every few frames, world teardown clears the map immediately via ResetSceneChanges
        constexpr uint64_t material_evict_grace_frames = 512;
        if (material_state_hashes.size() > cached_scene_materials.size())
        {
            slots_changed |= std::erase_if(material_state_hashes, [stamp](const auto& entry)
            {
                return entry.second.stamp != stamp && (resource_poll_frame - entry.second.last_seen_poll) > material_evict_grace_frames;
            }) != 0;
        }
        changed       |= slots_changed;
        if (slots_changed)
        {
            materials_with_changed_values.clear();
        }
        return changed;
    }

    bool Renderer::HaveLightsChanged()
    {
        bool changed = std::exchange(lights_invalidated, false);
        const uint64_t stamp = ++light_scan_stamp;
        for (Entity* entity : World::GetEntitiesLights())
        {
            if (!entity || !entity->GetActive())
            {
                continue;
            }
            if (Light* light = entity->GetComponent<Light>())
            {
                const uint64_t id   = entity->GetObjectId();
                const size_t current_hash = compute_light_hash(light, entity);
                auto [it, inserted] = light_state_hashes.try_emplace(id);
                it->second.stamp = stamp;
                if (inserted || it->second.hash != current_hash)
                {
                    it->second.hash = current_hash;
                    changed = true;
                }
            }
        }

        changed |= std::erase_if(light_state_hashes, [stamp](const auto& entry) { return entry.second.stamp != stamp; }) != 0;
        return changed;
    }

    bool Renderer::HavePathTracingLightsChanged()
    {
        bool changed = std::exchange(pt_lights_invalidated, false);
        const uint64_t stamp = ++pt_light_scan_stamp;
        for (Entity* entity : World::GetEntitiesLights())
        {
            if (!entity || !entity->GetActive())
            {
                continue;
            }
            if (Light* light = entity->GetComponent<Light>())
            {
                const uint64_t id       = entity->GetObjectId();
                const size_t props_hash = compute_pt_light_props_hash(light, entity);
                const Vector3& pos      = entity->GetPosition();
                const Vector3& fwd      = entity->GetForward();
                const float intensity   = light->GetIntensityRadiometric();
                auto [it, inserted]     = pt_light_states.try_emplace(id);
                if (inserted)
                {
                    it->second = { props_hash, pos, fwd, intensity, stamp };
                    changed = true;
                }
                else
                {
                    it->second.stamp = stamp;
                    const PathTracingLightState& prev = it->second;
                    const bool props_changed     = prev.hash != props_hash;
                    const bool pos_changed       = Vector3::DistanceSquared(prev.position, pos) > 1e-8f;
                    const bool dir_changed       = Vector3::Dot(prev.forward, fwd) < 0.99999f;
                    const bool intensity_changed = abs(prev.intensity - intensity) > max(1e-4f, abs(prev.intensity) * 0.005f);
                    if (props_changed || pos_changed || dir_changed || intensity_changed)
                    {
                        it->second = { props_hash, pos, fwd, intensity, stamp };
                        changed = true;
                    }
                }
            }
        }

        changed |= std::erase_if(pt_light_states, [stamp](const auto& entry) { return entry.second.stamp != stamp; }) != 0;
        return changed;
    }

}
