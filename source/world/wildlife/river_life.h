/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../world.h"
#include "../entity.h"
#include "../components/terrain.h"
#include "../components/camera.h"
#include "../terrain/river_network.h"
#include "wildlife_model.h"
#include <algorithm>
#include <array>
#include <random>

namespace spartan::river_life
{
    using namespace math;

    inline constexpr float reach        = 75.0f; // metres around the viewer that hold fish
    inline constexpr size_t shoal_count = 7;
    inline constexpr size_t shoal_size  = 6;

    // small fish that hold their place against the current and dart upstream when somebody comes close
    struct Shoal
    {
        size_t river   = 0;
        float distance = 0.0f; // metres from the spring
        float lane     = 0.0f; // share of the half width
        float phase    = 0.0f;
        float fright   = 0.0f;
        bool placed    = false;
        std::array<uint64_t, shoal_size> members{};
    };

    inline wildlife::Model model;
    inline std::array<Shoal, shoal_count> shoals;
    inline const RiverNetwork* source = nullptr;
    inline uint64_t root_id = 0;
    inline float search     = 0.0f;
    inline std::mt19937 generator(9127);

    inline void Clear(bool remove_entities)
    {
        if (root_id && remove_entities)
        {
            if (Entity* root = World::GetEntityById(root_id))
            {
                World::RemoveEntity(root);
            }
        }
        shoals  = {};
        model   = {};
        source  = nullptr;
        root_id = 0;
        search  = 0.0f;
        generator.seed(9127);
    }

    inline RiverNetwork::Point PointAt(const RiverNetwork::River& river, float distance)
    {
        const auto& points = river.points;
        auto next = std::lower_bound(points.begin(), points.end(), distance, [](const RiverNetwork::Point& point, float value)
        {
            return point.distance < value;
        });
        if (next == points.begin())
        {
            return points.front();
        }
        if (next == points.end())
        {
            return points.back();
        }
        const auto& a = *(next - 1);
        RiverNetwork::Point point = *next;
        const float t  = std::clamp((distance - a.distance) / std::max(point.distance - a.distance, 1e-3f), 0.0f, 1.0f);
        point.position = Vector3::Lerp(a.position, point.position, t);
        point.radius   = a.radius + (point.radius - a.radius) * t;
        point.tangent  = (a.tangent * (1.0f - t) + point.tangent * t).Normalized();
        return point;
    }

    inline void Tick(float dt)
    {
        Terrain* terrain = Terrain::FindActive();
        Camera* camera   = World::GetCamera();
        const std::shared_ptr<const RiverNetwork> network = terrain ? terrain->GetRiverNetwork() : nullptr;
        if (!network || !camera || network->GetFish().empty())
        {
            if (root_id)
            {
                Clear(true);
            }
            return;
        }
        if (source != network.get() || !World::GetEntityById(root_id))
        {
            Clear(true);
            Entity* root = World::CreateEntity();
            root->SetTransient(true);
            root->SetObjectName("River life");
            root_id = root->GetObjectId();
            source  = network.get();
        }

        Entity* root         = World::GetEntityById(root_id);
        const Vector3 origin = terrain->GetEntity()->GetPosition();
        const Vector3 viewer = camera->GetEntity()->GetPosition() - origin;
        const auto& rivers   = network->GetRivers();
        dt                   = std::clamp(dt, 0.0f, 0.1f);
        auto random = [](float low, float high)
        {
            return std::uniform_real_distribution<float>(low, high)(generator);
        };

        // the pools near the viewer, only looked for when a shoal needs a new home
        search -= dt;
        const bool homeless = std::any_of(shoals.begin(), shoals.end(), [](const Shoal& shoal) { return !shoal.placed; });
        if (homeless && search <= 0.0f)
        {
            search = 0.5f;
            static std::vector<std::pair<uint32_t, uint32_t>> pools;
            pools.clear();
            for (uint32_t r = 0; r < rivers.size(); ++r)
            {
                const auto& points = rivers[r].points;
                for (uint32_t i = 1; i + 1 < points.size(); ++i)
                {
                    const Vector3 offset = points[i].position - viewer;
                    const float fall     = (points[i - 1].position.y - points[i + 1].position.y) / std::max(points[i + 1].distance - points[i - 1].distance, 0.1f);
                    if (points[i].radius > 1.3f && fall < 0.05f && offset.LengthSquared() < reach * reach)
                    {
                        pools.emplace_back(r, i);
                    }
                }
            }
            for (Shoal& shoal : shoals)
            {
                if (shoal.placed || pools.empty())
                {
                    continue;
                }
                const auto [r, i] = pools[std::uniform_int_distribution<size_t>(0, pools.size() - 1)(generator)];
                shoal.river       = r;
                shoal.distance    = rivers[r].points[i].distance;
                shoal.lane        = random(-0.45f, 0.45f);
                shoal.phase       = random(0.0f, 2.0f * pi);
                shoal.fright      = 0.0f;
                shoal.placed      = true;
            }
        }

        for (size_t s = 0; s < shoals.size(); ++s)
        {
            Shoal& shoal = shoals[s];
            if (shoal.placed)
            {
                const Vector3 offset = PointAt(rivers[shoal.river], shoal.distance).position - viewer;
                shoal.placed         = offset.LengthSquared() < reach * reach * 1.4f;
                if (offset.LengthSquared() < 4.0f * 4.0f && shoal.fright < 0.1f)
                {
                    shoal.fright = 1.0f;
                }
            }
            if (!shoal.placed)
            {
                for (uint64_t id : shoal.members)
                {
                    if (Entity* entity = id ? World::GetEntityById(id) : nullptr)
                    {
                        entity->SetActive(false);
                    }
                }
                continue;
            }

            const auto& river = rivers[shoal.river];
            shoal.fright      = std::max(shoal.fright - dt * 0.55f, 0.0f);
            shoal.phase       = fmodf(shoal.phase + dt, 2000.0f * pi);
            const float drift = 0.22f * sinf(shoal.phase * 0.21f + s) + 0.10f * sinf(shoal.phase * 0.53f);
            shoal.distance    = std::clamp(shoal.distance + dt * (drift - 3.2f * shoal.fright * shoal.fright), 2.0f, std::max(river.points.back().distance - 2.0f, 2.0f));

            for (size_t i = 0; i < shoal_size; ++i)
            {
                const float own  = shoal.phase + i * 2.4f;
                const float back = static_cast<float>(i) * 0.38f + 0.25f * sinf(own * 0.43f);
                const auto point = PointAt(river, shoal.distance + back);
                const float room = std::max(point.radius - 0.5f, 0.2f);
                const float lane = std::clamp(shoal.lane * point.radius + (static_cast<float>(i % 3) - 1.0f) * 0.34f + 0.22f * sinf(own * 0.31f), -room * 0.75f, room * 0.75f);
                const Vector2 side = point.Side();
                Vector3 position   = point.position + Vector3(side.x * lane, 0.0f, side.y * lane);
                const float bed    = network->Evaluate(position.x, position.z, position.y + 1.0f).height;
                const float depth  = position.y - bed;

                Entity* entity = shoal.members[i] ? World::GetEntityById(shoal.members[i]) : nullptr;
                if (depth < 0.22f)
                {
                    if (entity)
                    {
                        entity->SetActive(false);
                    }
                    continue;
                }
                const float size = std::min(0.19f + 0.035f * static_cast<float>((i * 5 + s * 3) % 5), depth * 0.7f);
                if (!entity)
                {
                    entity = model.Spawn(root, network->GetFish().c_str(), "River fish", 0.38f, 60.0f);
                    if (!entity)
                    {
                        return;
                    }
                    shoal.members[i] = entity->GetObjectId();
                }
                // in the lower half of the water, just over the stones
                position.y = bed + depth * (0.42f + 0.10f * sinf(own * 0.37f));
                const float sway = 7.0f * sinf(own * 0.61f);
                const float yaw  = atan2f(-point.tangent.x, -point.tangent.y) * rad_to_deg + sway;
                entity->SetActive(true);
                entity->SetScaleLocal(Vector3::One * size);
                entity->SetPositionLocal(position + origin);
                entity->SetRotationLocal(Quaternion::FromEulerAngles(0.0f, yaw, 0.0f));
                if (Entity* tail = entity->GetChildByIndex(0))
                {
                    const float beat = sinf(own * (9.0f + 2.0f * static_cast<float>(i % 2)));
                    tail->SetRotationLocal(Quaternion::FromEulerAngles(0.0f, (14.0f + 18.0f * shoal.fright) * beat, 0.0f));
                }
            }
        }
    }
}
