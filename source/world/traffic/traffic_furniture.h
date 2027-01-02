// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once

#include "../entity.h"
#include "../roads/road_surface_layers.h"
#include "traffic_plan.h"
#include "../world.h"
#include "../components/render.h"
#include "../components/spline.h"
#include "../../geometry/mesh.h"
#include "../../resource/resource_cache.h"
#include <array>

namespace spartan::road_traffic
{
    // All approaches with the same timing share a single set of transforms.
    // Changing lights only toggles the relevant batches, even on a large map.
    class Furniture
    {
        static constexpr size_t colors = 3;
        static constexpr size_t groups = 8;
        static constexpr std::array names = {
            "signal_red", "signal_amber", "signal_green", "stop", "yield", "left", "right", "signals_ahead"
        };
        struct Batch
        {
            std::vector<Instance> instances;
            Render* first = nullptr; // shares the packed transforms across parts and colors during publication
        };
        std::array<Batch, groups> signals;
        std::array<Batch, names.size() - colors> signs;
        std::vector<Instance> markings;
        std::array<std::array<uint64_t, colors>, groups> variants{};
        uint64_t root_id = 0;

    public:
        static constexpr size_t signals_ahead = names.size() - 1;

        void Add(const math::Vector3& position, const math::Vector3& direction, size_t model, size_t group)
        {
            if (model >= names.size() || (model < colors && group >= groups)) return;
            // Imported fronts face local -Z, towards drivers travelling along +Z.
            Batch& batch = model < colors ? signals[group] : signs[model - colors];
            batch.instances.emplace_back().SetMatrix(math::Matrix(position,
                math::Quaternion::FromLookRotation(direction), math::Vector3::One));
        }

        void AddLine(const Edge& edge, const Approach& approach)
        {
            Entity* road = World::GetEntityById(edge.road);
            // A project can use the paint atlas for intersection bars on
            // local streets even when they have their own asphalt material.
            if (!road || world_systems::GetConfig().layered_roads_parent.empty()) return;
            const auto* spline = road->GetComponent<Spline>();
            if (!spline || edge.lane.Length() <= approach.LineSetback()) return;

            // Locate the stop station on the rendered road, including grade
            // and crossfall. The navigation lane itself has no bank angle.
            const Pose pose = edge.lane.Sample(edge.lane.Length() - approach.LineSetback());
            const Vector3 lateral = Flat(Vector3::Up.Cross(pose.tangent));
            const Vector3 target = pose.position - lateral * road_cross_section::TrafficOffset(edge.width);
            const auto& frames = spline->GetRoadFrames();
            const auto& matrix = road->GetMatrix();
            Vector3 center, right, up;
            float best = 2.0f * 2.0f;
            bool found = false;
            for (size_t i = 1; i < frames.size(); ++i)
            {
                const auto& a = frames[i - 1];
                const auto& b = frames[i];
                const Vector3 start = matrix * a.position;
                const Vector3 span = matrix * b.position - start;
                const float t = std::clamp((target - start).Dot(span) / std::max(span.LengthSquared(), 0.00001f), 0.0f, 1.0f);
                const Vector3 point = start + span * t;
                const float error = Vector3::DistanceSquared(point, target);
                if (error >= best) continue;
                const Vector3 local = a.position + (b.position - a.position) * t;
                right = (matrix * (local + a.right + (b.right - a.right) * t) - point).Normalized();
                if (right.Dot(lateral) < 0) right = -right;
                up = span.Cross(right).Normalized();
                if (up.y < 0) up = -up;
                center = point + up * 0.005f;
                best = error;
                found = true;
            }
            if (!found || up.y < 0.8f) return;

            // One continuous bar for STOP and signals, a broken line for
            // yield. Cover only the approaching half, clear of the divider.
            const float inner = road_cross_section::FourLanes(edge.width) ? 0.20f : 0.08f;
            const float width = road_cross_section::EdgeOffset(edge.width) - inner - 0.08f;
            const int count = approach.control == Control::Yield ? std::max(2, static_cast<int>(std::round(width / 0.85f))) : 1;
            const float length = (width - (count - 1) * 0.30f) / count;
            const auto rotation = math::Quaternion::FromLookRotation(right, up);
            for (int i = 0; i < count; ++i)
            {
                const float offset = inner + length * 0.5f + i * (length + 0.30f);
                markings.emplace_back().SetMatrix(math::Matrix(center + right * offset, rotation, Vector3(0.30f, 1, length)));
            }
        }

        void Publish(const std::string& directory)
        {
            if (directory.empty() || root_id) return;
            Entity* root = World::CreateEntity();
            root->SetTransient(true);
            root->SetObjectName("traffic_controls");
            root_id = root->GetObjectId();
            if (!markings.empty())
            {
                Render* paint = root->AddComponent<Render>();
                paint->SetMesh(MeshType::Quad);
                paint->SetMaterial(layered_road_surface::MaterialFor(1));
                paint->SetFlag(RenderFlags::CastsShadows, false);
                paint->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
                paint->SetFlag(RenderFlags::ExcludeFromRayTracing);
                paint->SetMaxRenderDistance(180.0f);
                paint->TakeInstances(std::move(markings));
            }

            // Bake part transforms into the mesh, retaining the authored metre scale.
            const uint32_t flags = (Mesh::GetDefaultFlags() & ~static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale))
                | static_cast<uint32_t>(MeshFlags::ImportCombineMeshes)
                | static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry);
            for (size_t model = 0; model < names.size(); ++model)
            {
                Entity* prototype = nullptr;
                for (size_t group = 0; group < (model < colors ? groups : 1); ++group)
                {
                    Batch& batch = model < colors ? signals[group] : signs[model - colors];
                    if (!batch.first && batch.instances.empty()) continue;
                    if (!prototype)
                    {
                        const std::string path = directory + names[model] + ".glb";
                        auto mesh = ResourceCache::Load<Mesh>(World::ResolveResourcePath(path, path), flags);
                        prototype = mesh ? mesh->GetRootEntity() : nullptr;
                        if (!prototype) break;
                        // Keep the import template independent of this traffic manager.
                        // The resource cache reuses it across graph rebuilds and play sessions.
                        prototype->SetTransient(true);
                        prototype->SetActive(false);
                    }

                    Entity* instance = prototype->Clone();
                    instance->SetParent(root);
                    instance->SetObjectName(names[model]);
                    if (model >= colors) instance->AddTag("traffic_signs");
                    std::vector<Entity*> parts{instance};
                    instance->GetDescendants(&parts);
                    for (Entity* part : parts)
                    {
                        part->SetTransient(true);
                        Render* render = part->GetComponent<Render>();
                        if (!render || !render->GetMesh()) continue;
                        render->SetMaxRenderDistance(300.0f);
                        render->SetMaxShadowDistance(60.0f);
                        render->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
                        render->SetFlag(RenderFlags::ExcludeFromRayTracing);
                        if (batch.first)
                            render->SetInstances(batch.first->GetSceneData().instances.Get(), true, batch.first);
                        else
                        {
                            render->TakeInstances(std::move(batch.instances));
                            batch.first = render;
                        }
                    }
                    if (model < colors) variants[group][model] = instance->GetObjectId();
                    instance->SetActive(model == 0 || model >= colors);
                }
            }
            signals = {};
            signs = {};
        }

        void SetSignal(size_t group, size_t model)
        {
            if (group >= groups || model >= colors) return;
            for (size_t color = 0; color < colors; ++color)
                if (const uint64_t id = variants[group][color])
                    if (Entity* batch = World::GetEntityById(id))
                        batch->SetActive(model == color);
        }

        void Clear()
        {
            if (root_id)
                if (Entity* root = World::GetEntityById(root_id))
                    World::RemoveEntity(root);
            root_id = 0;
            variants = {};
            markings.clear();
            signals = {};
            signs = {};
        }
    };
}
