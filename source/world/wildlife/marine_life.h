/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../world.h"
#include "../world_systems.h"
#include "../entity.h"
#include "../components/water.h"
#include "../components/terrain.h"
#include "../components/camera.h"
#include "../components/render.h"
#include "wildlife_model.h"
#include "../../file_system/file_system.h"
#include "../../rendering/renderer.h"
#include "../environment/ocean_wake.h"
#include <array>
#include <random>

namespace spartan::marine_life
{
    using namespace math;

    struct Habitat
    {
        const char* name;
        const char* asset;
        int coastal_groups, ocean_groups, members;
        float length, orbit, speed, depth, clearance, beat_rate;
    };

    inline const Habitat habitats[Water::SpeciesCount] = {
        { "Schooling fish", "fish", 4, 3, 7, .65f, 5, 1.6f, 2, .28f, 13 },
        { "Shark",          "shark", 1, 3, 1, 3.2f, 13, 2.5f, 2.2f, .8f, 4.5f },
        { "Jellyfish",      "jellyfish", 4, 2, 2, .75f, 1.8f, .18f, 1.6f, .7f, 2.8f },
        { "Whale",          "whale", 1, 2, 1, 11, 24, 2.8f, 4, 2.8f, 1.7f },
        { "Crab",           "crab", 5, 2, 1, .45f, 1.4f, .22f, 0, .08f, 9 },
        { "Sea turtle",     "sea_turtle", 1, 1, 1, 1.1f, 7, .82f, 1.65f, .45f, 3.4f }
    };

    struct Group
    {
        Vector3 center;
        float phase = 0, retry = 0, cycle = 0, dive_phase = 0;
        bool placed = false;
        std::array<uint64_t, 7> members{};
    };

    inline std::array<wildlife::Model, Water::SpeciesCount> models;
    inline std::array<std::vector<Group>, Water::SpeciesCount> groups;
    inline std::array<world_systems::MarinePopulation, Water::SpeciesCount> populations;
    inline std::array<std::vector<Vector3>, Water::SpeciesCount> habitat_centers;
    inline uint64_t root_id = 0, ocean_id = 0;
    inline std::mt19937 generator(3541);

    inline void Clear(bool remove_entities)
    {
        for (const auto& population : groups)
        {
            for (const Group& group : population)
            {
                for (uint64_t id : group.members)
                {
                    if (id)
                    {
                        OceanWake::Displace(id, nullptr, 0);
                    }
                }
            }
        }
        if (root_id && remove_entities)
            if (Entity* root = World::GetEntityById(root_id)) World::RemoveEntity(root);
        groups = {};
        models = {};
        populations = {};
        habitat_centers = {};
        root_id = ocean_id = 0;
        generator.seed(3541);
    }

    inline void Tick(float dt)
    {
        const Water* water = Renderer::GetActiveOcean();
        Camera* camera = World::GetCamera();
        if (!water || !camera || !water->GetEntity()->GetActive() || water->GetBiome() == Water::None ||
            !water->GetSpeciesMask() || water->GetPopulation() <= 0)
        {
            if (root_id) Clear(true);
            return;
        }
        const uint64_t owner = water->GetEntity()->GetObjectId();
        if (ocean_id != owner) Clear(true);
        Entity* root = root_id ? World::GetEntityById(root_id) : nullptr;
        if (!root)
        {
            Clear(false);
            root = World::CreateEntity();
            root->SetTransient(true);
            root->SetObjectName("Marine life");
            root_id = root->GetObjectId();
            ocean_id = owner;
            // Resolve project models and habitat markers once, before spawning any groups.
            const auto& rules = world_systems::GetConfig().marine_populations;
            const std::string directory = World::GetResourceDirectory() + "wildlife/";
            for (uint32_t i = 0; i < Water::SpeciesCount; ++i)
            {
                const Habitat& habitat = habitats[i];
                auto& rule = populations[i];
                rule.asset = habitat.asset;
                rule.coastal_groups = habitat.coastal_groups;
                rule.ocean_groups = habitat.ocean_groups;
                if (auto it = rules.find(habitat.asset); it != rules.end()) rule = it->second;
                if (!FileSystem::Exists(directory + rule.asset + ".fauna"))
                {
                    rule.coastal_groups = rule.ocean_groups = 0;
                    continue;
                }
                if (rule.habitat_tag.empty() || rule.radius <= 0) continue;
                for (Entity* marker : World::GetEntities())
                    if (marker->GetActive() && marker->HasTag(rule.habitat_tag))
                        habitat_centers[i].push_back(marker->GetPosition());
            }
        }
        const Vector3 viewer = camera->GetEntity()->GetPosition();
        Terrain* terrain = Terrain::FindActive();
        if (terrain && !terrain->HasHeightfield()) return;
        const TerrainGridMapping grid = terrain ? terrain->GetGridMapping() : TerrainGridMapping{};
        const Matrix inverse = terrain ? terrain->GetEntity()->GetMatrix().Inverted() : Matrix::Identity;
        auto sample_bed = [&](const Vector3& position, float& bed)
        {
            if (!terrain) return false;
            // Terrain height queries clamp beyond the last grid cell. Open water has no seabed there.
            const Vector3 local = inverse * Vector3(position.x, 0, position.z);
            return fabsf(local.x) <= grid.offset_x && fabsf(local.z) <= grid.offset_z &&
                terrain->SampleHeight(position.x, position.z, bed);
        };
        const float sea = water->GetSeaLevel();
        const float layer = std::min(0.0f, viewer.y + 2 - sea);
        bool placed_group = false;
        dt = std::clamp(dt, 0.0f, .1f);
        auto random = [](float low, float high) { return std::uniform_real_distribution<float>(low, high)(generator); };

        for (uint32_t index = 0; index < Water::SpeciesCount; ++index)
        {
            auto species = static_cast<Water::Species>(index);
            const Habitat& habitat = habitats[index];
            const bool coastal = water->GetBiome() == Water::Coastal;
            const float abundance = water->GetPopulation();
            const bool turtle = species == Water::SeaTurtle;
            const auto& rule = populations[index];
            const auto& centers = habitat_centers[index];
            int capacity = coastal ? rule.coastal_groups : rule.ocean_groups;
            if (rule.max_depth > 0 && layer < -rule.max_depth)
                capacity = 0;
            else if (coastal && !centers.empty())
            {
                const bool near_habitat = std::any_of(centers.begin(), centers.end(), [&](const Vector3& marker)
                {
                    Vector3 delta = marker - viewer;
                    delta.y = 0;
                    return delta.LengthSquared() < rule.radius * rule.radius;
                });
                if (!near_habitat) capacity = rule.ocean_groups;
            }
            const size_t count = water->GetSpeciesMask() & (1u << index) ? static_cast<size_t>(ceilf(capacity * abundance)) : 0;
            auto& population = groups[index];
            while (population.size() > count)
            {
                for (uint64_t id : population.back().members)
                {
                    if (!id) continue;
                    OceanWake::Displace(id, nullptr, 0);
                    if (Entity* entity = World::GetEntityById(id)) World::RemoveEntity(entity);
                }
                population.pop_back();
            }
            population.resize(count);
            for (Group& group : population)
            {
                Vector3 offset = group.center - viewer;
                offset.y = 0;
                if (offset.LengthSquared() > 110*110 || fabsf(layer - group.center.y) > 40) group.placed = false;
                if (!group.placed)
                {
                    for (uint64_t id : group.members)
                        if (id) if (Entity* entity = World::GetEntityById(id)) entity->SetActive(false);
                    group.retry -= dt;
                    if (group.retry > 0 || placed_group) continue;
                    group.retry = random(.7f, 1.6f);
                    const float angle = random(0, 2*pi);
                    const float range = random(5, species == Water::Whale ? 80.0f : 48.0f);
                    group.center = viewer + Vector3(cosf(angle)*range, 0, sinf(angle)*range);
                    group.center.y = turtle ? 0.0f : layer;
                    if (turtle)
                    {
                        // Check the entire swimming loop before spawning near a beach.
                        bool clear = true;
                        for (int k = 0; k < 8 && clear; ++k)
                        {
                            const float bearing = k*pi*.25f;
                            const Vector3 spot = group.center + Vector3(sinf(bearing), 0, cosf(bearing))*habitat.orbit;
                            float floor = 0;
                            clear = !sample_bed(spot, floor) || sea - floor > habitat.depth + habitat.clearance + .2f;
                        }
                        if (!clear) continue;
                        group.dive_phase = &group == &population.front() ? 0.0f : random(0, 2*pi);
                    }
                    group.phase = random(0, 2*pi);
                    group.cycle = group.phase;
                    group.placed = true;
                }
                const bool spawning = group.retry > 0;
                group.cycle = fmodf(group.cycle + dt*habitat.beat_rate, 2*pi);
                group.phase += dt * habitat.speed / habitat.orbit;
                if (turtle) group.dive_phase = fmodf(group.dive_phase + dt*2*habitat.speed/habitat.orbit, 2*pi);
                bool occupied = false;
                for (int i = 0; i < habitat.members; ++i)
                {
                    const float angle = group.phase + .16f*i;
                    const float radius = habitat.orbit + .55f*(i%3);
                    Vector3 pos = group.center + Vector3(sinf(angle)*radius, 0, cosf(angle)*radius);
                    float bed = 0;
                    const bool grounded = sample_bed(pos, bed);
                    const float vertical_travel = species == Water::Whale || species == Water::Shark ? .89f : .48f;
                    const float depth = habitat.depth * (1 + vertical_travel*sinf(angle*2)) + .15f*(i%3);
                    pos.y = sea + group.center.y - depth;
                    float surface = sea, pitch = 0, breath = 0, dive_speed = 0;
                    if (turtle)
                    {
                        // A shallow arc near the top of each dive leaves time to raise the snout and breathe.
                        const float dive = .5f - .5f*cosf(group.dive_phase);
                        breath = 1.0f - std::min(1.0f, 4.0f*dive);
                        dive_speed = habitat.depth*dive*sinf(group.dive_phase)*2*habitat.speed/habitat.orbit;
                        pitch = atan2f(dive_speed, habitat.speed)*rad_to_deg;
                        Renderer::GetOceanHeight(pos.x, pos.z, surface);
                        pos.y = sea + (surface - sea)*(1.0f - dive) - .095f - habitat.depth*dive*dive;
                    }
                    if (species == Water::Crab) pos.y = bed + habitat.clearance;
                    Entity* entity = group.members[i] ? World::GetEntityById(group.members[i]) : nullptr;
                    if ((species == Water::Crab && (!grounded || sea-bed > 25 || sea-bed < .25f)) ||
                        (species != Water::Crab && grounded && pos.y < bed + habitat.clearance))
                    {
                        if (entity) entity->SetActive(false);
                        continue;
                    }
                    occupied = true;
                    const float size = habitat.length * (1-.05f*(i%4));
                    if (!entity)
                    {
                        entity = models[index].Spawn(root, rule.asset.c_str(), habitat.name, species == Water::Jellyfish ? .22f : .42f, 160);
                        if (!entity) continue;
                        entity->SetScaleLocal(Vector3::One * size);
                        group.members[i] = entity->GetObjectId();
                    }
                    entity->SetActive(true);
                    entity->SetPositionLocal(pos);
                    const float yaw = angle*rad_to_deg + (species == Water::Crab ? 0 : 90);
                    entity->SetRotationLocal(Quaternion::FromEulerAngles(pitch,yaw,0));
                    const float beat = sinf(group.cycle + i);
                    if (turtle)
                    {
                        // Both foreflippers drive the stroke together, feathering on the return.
                        const float sweep = cosf(group.cycle);
                        for (Entity* part : entity->GetChildren())
                        {
                            const auto& name = part->GetObjectName();
                            const float side = part->GetPositionLocal().x > 0 ? 1.0f : -1.0f;
                            if (name == "head")
                                part->SetRotationLocal(Quaternion::FromEulerAngles(-23*breath - 2*beat, 5*sweep, 0));
                            else if (name == "front_l" || name == "front_r")
                                part->SetRotationLocal(Quaternion::FromEulerAngles(-18*sweep, side*(6 - 14*sweep), side*(27*beat - 6)));
                            else
                                part->SetRotationLocal(Quaternion::FromEulerAngles(6*sweep, side*6*beat, side*4*sweep));
                        }
                    }
                    else if (species == Water::Crab)
                    {
                        for (Entity* part : entity->GetChildren())
                        {
                            const std::string& name = part->GetObjectName();
                            const float side = part->GetPositionLocal().x > 0 ? 1.0f : -1.0f;
                            if (name == "claw_l" || name == "claw_r")
                                part->SetRotationLocal(Quaternion::FromEulerAngles(-8+6*side*beat,side*8*beat,0));
                            else
                            {
                                const float step = name == "legs0_l" || name == "legs1_r" ? beat : -beat;
                                part->SetRotationLocal(Quaternion::FromEulerAngles(0,step*6,side*std::max(0.0f,step)*12));
                            }
                        }
                    }
                    else if (Entity* joint = entity->GetChildByIndex(0))
                    {
                        if (species == Water::Jellyfish)
                        {
                            entity->SetScaleLocal(Vector3(1+.10f*beat,1-.16f*beat,1+.10f*beat)*size);
                            joint->SetScaleLocal(Vector3(1,1+.24f*beat,1));
                            joint->SetRotationLocal(Quaternion::FromEulerAngles(7*cosf(group.cycle+i),0,0));
                        }
                        else
                            joint->SetRotationLocal(species == Water::Whale ? Quaternion::FromEulerAngles(18*beat,0,0) : Quaternion::FromEulerAngles(0,24*beat,0));
                    }

                    // Surfacing swimmers gently disturb the water through the ocean wake solver.
                    if (species == Water::Whale || species == Water::Shark || turtle)
                    {
                        const float dorsal_y    = pos.y + size * 0.14f;
                        const float water_above = surface - dorsal_y;
                        const float footprint   = size * 0.48f;
                        const float influence   = OceanWake::SurfaceInfluence(std::max(water_above, 0.0f), footprint);
                        if (influence > 0.06f && offset.LengthSquared() < 60.0f * 60.0f)
                        {
                            const float ang_speed   = habitat.speed / std::max(habitat.orbit, 0.5f);
                            const float vx          = cosf(angle) * radius * ang_speed;
                            const float vz          = -sinf(angle) * radius * ang_speed;
                            const float vy          = turtle ? -dive_speed : -habitat.depth * vertical_travel * 2.0f * ang_speed * cosf(angle * 2.0f);
                            const float body_radius = std::clamp(size * 0.15f, 0.45f, 1.8f);
                            const float body_vol    = std::min(0.022f * size * size, 0.85f) * influence;
                            const float breach_aer  = water_above < 0.08f ? std::clamp((0.08f - water_above) * 0.45f, 0.0f, 0.22f) : 0.0f;
                            const OceanWakeColumn column = { pos.x, pos.z, body_vol, body_radius, vx, vy, vz, breach_aer };
                            OceanWake::Displace(entity->GetObjectId(), &column, 1);
                        }
                        else
                        {
                            OceanWake::Displace(entity->GetObjectId(), nullptr, 0);
                        }
                    }
                }
                if (occupied && spawning)
                {
                    placed_group = true;
                    group.retry = 0;
                }
                group.placed = occupied;
                if (!occupied && group.retry <= 0) group.retry = random(.7f, 1.6f);
            }
        }
    }
}
