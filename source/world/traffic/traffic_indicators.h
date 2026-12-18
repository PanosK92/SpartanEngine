// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "../entity.h"
#include "../world.h"
#include "../world_systems.h"
#include "../components/render.h"
#include "../../geometry/generated_cache.h"
#include "../../geometry/mesh.h"
#include "../../resource/resource_cache.h"
#include "../../rhi/vertex.h"

namespace spartan::road_traffic
{
    // The authored lens meshes can combine both sides of the car. Draw just the
    // illuminated faces as a single child, shared by cars with the same layout.
    inline Entity* AttachIndicators(Entity* body, const world_systems::TrafficVehicle& vehicle)
    {
        using namespace math;
        const auto& layout = vehicle.indicators;
        if (!body || layout == world_systems::TrafficIndicators{}) return nullptr;

        generated_cache::Hash hash;
        hash.Add(layout);
        const std::string name = "traffic_indicators_" + std::to_string(hash.value);
        auto mesh = ResourceCache::GetByName<Mesh>(name);
        if (!mesh)
        {
            std::vector<RHI_Vertex_PosTexNorTan> vertices;
            std::vector<uint32_t> indices;
            auto add = [&](const world_systems::TrafficLens& lens, const Vector3& normal)
            {
                if (lens.width <= 0 || lens.height <= 0) return;
                const Vector3 center(lens.x, lens.y, lens.z);
                const Vector3 tangent = Vector3::Up.Cross(normal);
                const Vector3 x = tangent * (lens.width * 0.5f);
                const Vector3 y = Vector3::Up * (lens.height * 0.5f);
                const uint32_t i = static_cast<uint32_t>(vertices.size());
                vertices.emplace_back(center - x - y, Vector2(0, 1), normal, tangent);
                vertices.emplace_back(center + x - y, Vector2(1, 1), normal, tangent);
                vertices.emplace_back(center + x + y, Vector2(1, 0), normal, tangent);
                vertices.emplace_back(center - x + y, Vector2(0, 0), normal, tangent);
                indices.insert(indices.end(), {i, i+1, i+2, i, i+2, i+3});
            };
            add(layout.front, Vector3::Forward);
            add(layout.rear, -Vector3::Forward);
            add(layout.side, Vector3::Right);
            if (vertices.empty()) return nullptr;
            mesh = std::make_shared<Mesh>();
            mesh->SetObjectName(name);
            mesh->AddGeometry(vertices, indices);
            mesh->CreateGpuBuffers();
            mesh = ResourceCache::Cache(mesh);
        }

        auto amber = ResourceCache::GetByName<Material>("traffic_indicator_amber");
        if (!amber)
        {
            amber = std::make_shared<Material>();
            amber->SetObjectName("traffic_indicator_amber");
            amber->SetColor(Color(1.0f, 0.22f, 0.005f, 1.0f));
            amber->SetProperty(MaterialProperty::EmissiveColorR, 1.0f);
            amber->SetProperty(MaterialProperty::EmissiveColorG, 0.22f);
            amber->SetProperty(MaterialProperty::EmissiveIntensity, 3.0f);
            // Mirroring the right-hand lenses reverses their winding.
            amber->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
        }

        Entity* indicator = World::CreateEntity();
        indicator->SetObjectName("traffic_indicator");
        indicator->SetTransient(true);
        indicator->SetParent(body);
        Render* render = indicator->AddComponent<Render>();
        render->SetOwnedMesh(mesh);
        render->SetMaterial(amber);
        render->SetFlag(RenderFlags::CastsShadows, false);
        render->SetFlag(RenderFlags::ExcludeFromRayTracing);
        render->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
        render->SetMaxRenderDistance(125.0f);
        indicator->SetActive(false);
        return indicator;
    }

    inline void FlashIndicators(Entity* indicator, int direction, bool lit)
    {
        if (!indicator) return;
        if (lit && direction)
            indicator->SetScaleLocal(math::Vector3(direction < 0 ? -1.0f : 1.0f, 1.0f, 1.0f));
        indicator->SetActive(lit && direction != 0);
    }
}
