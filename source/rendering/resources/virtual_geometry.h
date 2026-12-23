/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
*/

#pragma once

#include "../renderer_internal.h"
#include "geometry_buffer.h"
#include "../../geometry/mesh.h"
#include "../../memory/frame_allocator.h"
#include "../../world/components/camera.h"
#include "../../world/components/render.h"
#include "../../world/entity.h"

namespace spartan::Renderer
{
    inline TConsoleVar<float> geometry_error_pixels("r.geometry_error_pixels", 2.5f, "Maximum projected geometric error in output pixels");
    // Register before the first world loads so its canopy setting can be applied and restored.
    inline TConsoleVar<float> canopy_pixels("r.geometry_canopy_pixels", 180.0f, "Maximum projected canopy diameter in output pixels for the baked virtual parent page");

    inline float GeometryErrorPixels(Render* render)
    {
        // The first calls can come from multiple cluster workers.
        static const bool migrated = []()
        {
            const float value = geometry_error_pixels.GetValue();
            if (value == 1.0f || value == 1.5f)
            {
                geometry_error_pixels.SetValue(2.5f);
            }
            return true;
        }();
        (void)migrated;
        const float pixels = std::max(0.1f, geometry_error_pixels.GetValue());
        if (render && render->GetMesh() && (render->GetMesh()->GetFlags() & static_cast<uint32_t>(MeshFlags::FoliageCardClusters)))
        {
            const uint32_t impostor_sub = render->GetMesh()->GetImpostorSubMesh();
            const uint32_t canopy_sub   = impostor_sub < render->GetMesh()->GetSubMeshCount() ? impostor_sub : 1u;
            return (render->GetSubMeshIndex() == canopy_sub ? 1.65f : 1.35f) * pixels;
        }
        return pixels;
    }

    inline bool SelectObjectParent(Render* render, Sb_DrawData& draw, Camera* camera,
        const math::Vector3& position, const math::Vector3& forward, float projection, float error_pixels)
    {
        const auto& first = render->GetMesh()->GetSubMesh(render->GetSubMeshIndex()).parent_page;
        if (render->GetMesh()->GetFlags() & static_cast<uint32_t>(MeshFlags::FoliageCardClusters)) return false;
        const auto& box = render->GetBoundingBox();
        const float depth = camera->GetProjectionType() == Projection_Perspective ?
            std::max(camera->GetNearPlane(), math::Vector3::Dot(box.GetCenter() - position, forward) - box.GetExtents().Length()) : 1.0f;
        const float max_error = depth * error_pixels;
        const GeometryParentPage* page = nullptr;
        uint32_t vertices = 0;
        for (auto* candidate = first.get(); candidate; candidate = candidate->coarser.get())
        {
            const uint32_t base = candidate->uses_root_vertices ? draw.geometry_vertex_offset : candidate->vertices;
            if (candidate->error * projection <= max_error && GeometryBuffer::IsResident(base + candidate->vertex_count,
                candidate->indices + candidate->index_count))
            {
                page = candidate;
                vertices = base;
            }
        }
        if (!page) return false;
        draw.geometry_vertex_offset = vertices;
        if (!page->uses_root_vertices) draw.previous_vertex_offset = 0;
        draw.geometry_bounds_min = page->bounds.GetMin();
        draw.geometry_bounds_extent = page->bounds.GetSize();
        draw.geometry_bounds_diag = draw.geometry_bounds_extent.Length();
        draw.geometry_first_index = page->indices;
        draw.geometry_meshlet_offset = page->meshlet;
        draw.geometry_meshlet_count = page->meshlet_count;
        draw.meshlet_vertex_base = page->remaps;
        draw.meshlet_micro_base = page->micro;
        return true;
    }

    struct ExpandedClusterPlan
    {
        struct Range
        {
            const GeometryCluster* first = nullptr;
            math::BoundingBox bounds;
            uint32_t meshlet_count = 0;
            uint32_t page_offset = 0;
            uint32_t page_count = 0;
        };
        struct Level
        {
            ResidentGeometryPage page;
            float error = 0.0f;
        };
        std::vector<Range> ranges;
        std::vector<Level> levels;
        std::vector<GeometryBuffer::GeometryPageRequest> requests;
        uint64_t extra_meshlets = 0;
        float error_pixels = 0.0f;

        void Clear()
        {
            ranges.clear();
            levels.clear();
            requests.clear();
            extra_meshlets = 0;
        }
    };

    template<typename Measure>
    inline void PrepareExpandedClusters(const std::vector<GeometryCluster>& clusters, bool instanced,
        Measure&& needs_refinement, ExpandedClusterPlan& out)
    {
        out.Clear();
        // Native directories validate at most 16 refinements. A generated
        // page starts with 512 triangles and halves at each level.
        ResidentGeometryPage pages[16];
        float errors[16];
        for (size_t i = 0; i < clusters.size(); ++i)
        {
            const auto& cluster = clusters[i];
            float density = 0.0f;
            uint32_t count = 0;
            if (!cluster.refinements.empty() && needs_refinement(i, density))
            {
                if (instanced)
                {
                    count = GeometryBuffer::SelectInstancePagesParallel(cluster, density, pages, errors, out.requests);
                }
                else if (GeometryBuffer::SelectPageParallel(cluster, density, pages[0], out.requests))
                {
                    count = 1;
                    errors[0] = 0;
                }
            }
            if (out.levels.empty() && count == 0)
            {
                // Defer building the initial unrefined range until a resident refinement actually hits.
                continue;
            }
            if (out.levels.empty() && i > 0)
            {
                // Materialize the skipped coarse prefix [0, i) once on the first resident refinement.
                math::BoundingBox prefix_bounds = clusters[0].bounds;
                uint32_t prefix_meshlets = clusters[0].meshlet_count;
                for (size_t k = 1; k < i; ++k)
                {
                    prefix_meshlets += clusters[k].meshlet_count;
                    prefix_bounds.Merge(clusters[k].bounds);
                }
                out.ranges.push_back({&clusters[0], prefix_bounds, prefix_meshlets, 0u, 0u});
            }
            if (!count && !out.ranges.empty() && !out.ranges.back().page_count)
            {
                out.ranges.back().meshlet_count += cluster.meshlet_count;
                out.ranges.back().bounds.Merge(cluster.bounds);
            }
            else
            {
                out.ranges.push_back({&cluster, cluster.bounds, cluster.meshlet_count, static_cast<uint32_t>(out.levels.size()), count});
            }
            // Count each refined range's worst case on its worker, while the
            // page descriptors are hot. Unrefined ranges add no extra meshlets.
            uint32_t max_meshlets = cluster.meshlet_count;
            for (uint32_t j = count; j > 0; --j)
            {
                max_meshlets = std::max(max_meshlets, pages[j - 1].meshlet_count);
                out.levels.push_back({pages[j - 1], errors[j - 1]});
            }
            out.extra_meshlets += max_meshlets - cluster.meshlet_count;
        }
    }

    // A false return leaves scratch untouched. Only read the plan when a cluster
    // directory was actually visited for this draw.
    inline bool PrepareVisibleClusters(Render* render, const SubMesh& sub, Camera* camera,
        const math::Vector3& camera_position, const math::Vector3& forward, const math::Matrix& transform,
        float pixel_scale, ExpandedClusterPlan& out)
    {
        const math::Vector3 axis(std::abs(forward.x), std::abs(forward.y), std::abs(forward.z));
        const bool perspective = camera->GetProjectionType() == Projection_Perspective;
        const float near_plane = camera->GetNearPlane();
        const auto nearest_depth = [&](const math::Vector3& center, const math::Vector3& extent)
        {
            return perspective ?
                std::max(near_plane, math::Vector3::Dot(center - camera_position, forward) - math::Vector3::Dot(axis, extent)) : 1.0f;
        };
        // Match Camera::IsInViewFrustum, reusing the box already projected for depth.
        const auto visible = [&](const math::BoundingBox& box, const math::Vector3& center, const math::Vector3& extent)
        {
            return box.IsInfinite() || (!center.IsNaN() && !extent.IsNaN() && camera->GetFrustum().IsVisible(center, extent));
        };
        if (render->HasInstancing())
        {
            // Only bound the finest page the batch could use. The GPU walks the
            // resident pages for each instance at its own depth.
            const float scale_bound = render->GetInstanceScaleBound() * pixel_scale;
            const auto& bounds = render->GetBoundingBox();
            float depth = nearest_depth(bounds.GetCenter(), bounds.GetExtents());
            const auto& groups = render->GetInstanceBoundsGroups();
            // The instances around the camera, their clusters are measured one by one below.
            constexpr size_t max_near = 16;
            struct Near
            {
                float depth;
                uint32_t index;
            };
            thread_local std::vector<Near> near_instances;
            thread_local std::vector<math::Matrix> near_transforms;
            near_instances.clear();
            near_transforms.clear();
            float nearest = depth;
            if (depth == near_plane && !groups.empty())
            {
                // A forest tile can surround the camera even when its nearest visible
                // stand is across the road. Each group already includes wind padding.
                depth = std::numeric_limits<float>::max();
                const float near_range = 4.0f * sub.root.aabb.GetExtents().Length() * render->GetInstanceScaleBound();
                for (const auto& group : groups)
                {
                    const auto center = group.bounds.GetCenter();
                    const auto extent = group.bounds.GetExtents();
                    const float group_depth = nearest_depth(center, extent);
                    if (group_depth >= std::max(depth, near_range) || !visible(group.bounds, center, extent)) continue;
                    if (group_depth >= near_range)
                    {
                        depth = std::min(depth, group_depth);
                        continue;
                    }
                    // Standing under one tree must not ask for the finest leaves of every tree in its group.
                    for (uint32_t j = group.offset; j < group.offset + group.count; ++j)
                    {
                        const uint32_t index = render->GetGroupedInstanceIndex(j);
                        const auto& box = render->GetInstanceBounds(index);
                        const auto box_center = box.GetCenter();
                        const auto box_extent = box.GetExtents() + math::Vector3(render->GetInstanceWindPadding(index));
                        const float instance_depth = nearest_depth(box_center, box_extent);
                        if (visible(box, box_center, box_extent)) near_instances.push_back({instance_depth, index});
                    }
                }
                if (near_instances.size() > max_near)
                {
                    std::nth_element(near_instances.begin(), near_instances.begin() + max_near, near_instances.end(),
                        [](const Near& a, const Near& b) { return a.depth < b.depth; });
                    for (size_t j = max_near; j < near_instances.size(); ++j) depth = std::min(depth, near_instances[j].depth);
                    near_instances.resize(max_near);
                }
                nearest = depth;
                for (const Near& instance : near_instances)
                {
                    nearest = std::min(nearest, instance.depth);
                    near_transforms.push_back(render->GetInstanceData(instance.index).GetMatrix() * transform);
                }
            }
            if (sub.max_refinement_error * scale_bound / nearest <= 1.0f)
                return false;
            PrepareExpandedClusters(sub.clusters, true, [&](size_t i, float& density)
            {
                const auto& cluster = sub.clusters[i];
                float cluster_depth = depth;
                for (const math::Matrix& near_transform : near_transforms)
                {
                    math::Vector3 center, extent;
                    cluster.bounds.GetTransformedCenterExtents(near_transform, center, extent);
                    const float instance_depth = nearest_depth(center, extent);
                    if (instance_depth < cluster_depth && visible(cluster.bounds, center, extent)) cluster_depth = instance_depth;
                }
                density = scale_bound / cluster_depth;
                return cluster.error * density > 1.0f;
            }, out);
            return true;
        }
        PrepareExpandedClusters(sub.clusters, false, [&](size_t i, float& density)
        {
            const auto& cluster = sub.clusters[i];
            math::Vector3 center, extent;
            cluster.bounds.GetTransformedCenterExtents(transform, center, extent);
            density = pixel_scale / nearest_depth(center, extent);
            return cluster.error * density > 1.0f && visible(cluster.bounds, center, extent);
        }, out);
        return true;
    }

    struct ExpandedCommitSlot
    {
        const GeometryParentPage* proxy = nullptr;
        uint32_t proxy_vertices      = 0;
        uint32_t cluster_draw_base   = 0;
        uint32_t cluster_task_base   = 0;
        uint32_t proxy_draw          = UINT32_MAX;
        bool     commit_clusters     = false;
        bool     instanced           = false;
        bool     tree                = false;
        bool     bark                = false;
        bool     canopy              = false;
    };

    // Resolve the proxy on the root worker while the mesh is hot. Like the
    // cluster references above, its page belongs to the mesh for this frame.
    inline void PrepareExpandedProxy(Render* render, ExpandedCommitSlot& slot)
    {
        Mesh* mesh = render->GetMesh();
        const uint32_t impostor_sub = mesh->GetImpostorSubMesh();
        const uint32_t canopy_sub = impostor_sub < mesh->GetSubMeshCount() ? impostor_sub : 1u;
        const uint32_t sub = render->GetSubMeshIndex();
        slot.tree = (mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::FoliageCardClusters)) != 0;
        slot.bark = slot.tree && sub != canopy_sub && canopy_sub < mesh->GetSubMeshCount() &&
            mesh->GetSubMesh(canopy_sub).parent_page && mesh->GetSubMesh(canopy_sub).parent_page->baked_rgba;
        const auto& proxy = mesh->GetSubMesh(slot.bark ? canopy_sub : sub).parent_page;
        if (!proxy) return;
        const uint32_t vertices = proxy->uses_root_vertices ? render->GetVertexOffset() : proxy->vertices;
        if (slot.bark || GeometryBuffer::IsResident(vertices + proxy->vertex_count, proxy->indices + proxy->index_count))
        {
            slot.proxy = proxy.get();
            slot.proxy_vertices = vertices;
            slot.canopy = slot.tree && sub == canopy_sub;
        }
    }

    inline void PlanExpandedCommit(uint32_t instance_count, uint32_t capacity, uint64_t& instance_budget, uint64_t& meshlet_budget,
        const ExpandedClusterPlan* plan, ExpandedCommitSlot& slot)
    {
        if (plan)
        {
            const uint32_t batches = (instance_count + INSTANCE_CULL_BATCH_SIZE - 1) / INSTANCE_CULL_BATCH_SIZE;
            const uint32_t extra_draws = static_cast<uint32_t>((plan->ranges.size() - 1) + (slot.instanced ? plan->levels.size() : 0));
            const uint64_t extra_tasks = (plan->ranges.size() - 1) * uint64_t(batches);
            if (extra_draws <= capacity - m_indirect_draw_count && extra_tasks + m_cull_task_count <= renderer_max_cull_tasks)
            {
                slot.commit_clusters     = true;
                slot.cluster_draw_base   = m_indirect_draw_count;
                slot.cluster_task_base   = m_cull_task_count;
                m_indirect_draw_count   += extra_draws;
                m_cull_task_count       += static_cast<uint32_t>(extra_tasks);
                instance_budget         += uint64_t(plan->ranges.size() - 1) * instance_count;
                meshlet_budget += uint64_t(instance_count) * plan->extra_meshlets;
            }
        }
        if (slot.proxy && m_indirect_draw_count < capacity)
        {
            slot.proxy_draw = m_indirect_draw_count++;
        }
    }

    inline void WriteIndirectCullTasks(uint32_t task_offset, uint32_t draw, uint32_t instances,
        uint32_t canopy_draw = 0u, uint32_t refinement = 0u)
    {
        Sb_CullTask* task = m_cull_tasks.data() + task_offset;
        for (uint32_t i = 0; i < instances; i += INSTANCE_CULL_BATCH_SIZE, ++task)
            *task = { draw, canopy_draw, std::min(i + INSTANCE_CULL_BATCH_SIZE, instances) - 1u, refinement };
    }

    inline void CommitExpandedClustersAt(Render* render, uint32_t first_draw, uint32_t first_task,
        uint32_t instance_count, const ExpandedClusterPlan& plan, const ExpandedCommitSlot& slot,
        uint32_t base_canopy_draw = 0u, uint32_t extra_canopy_draw = 0u,
        const GeometryParentPage* canopy_proxy = nullptr, float diameter_pixels = 0.0f)
    {
        if (!slot.commit_clusters)
        {
            // Draw or task budget exhausted. The root is still resident and reserved.
            WriteIndirectCullTasks(first_task, first_draw, instance_count);
            return;
        }
        const auto base = m_indirect_draw_data[first_draw];
        const bool instanced = slot.instanced;
        const uint32_t batches = (instance_count + INSTANCE_CULL_BATCH_SIZE - 1) / INSTANCE_CULL_BATCH_SIZE;
        const float error_pixels = plan.error_pixels;
        uint32_t draw_cursor = slot.cluster_draw_base;
        uint32_t task_cursor = slot.cluster_task_base;
        for (size_t c = 0; c < plan.ranges.size(); ++c)
        {
            const ExpandedClusterPlan::Range& range = plan.ranges[c];
            const GeometryCluster& cluster = *range.first;
            const uint32_t draw = c == 0 ? first_draw : draw_cursor++;
            auto& coarse = m_indirect_draw_data[draw];
            if (c != 0)
            {
                coarse = base;
                m_indirect_renders[draw] = render;
            }
            coarse.geometry_meshlet_offset += cluster.first_meshlet;
            coarse.geometry_meshlet_count = range.meshlet_count;
            coarse.cluster_center = range.bounds.GetCenter();
            const auto extent = range.bounds.GetSize();
            coarse.cluster_radius = (extent * 0.5f).Length();
            coarse.cluster_error = cluster.error / error_pixels;
            coarse.previous_vertex_offset = 0;
            if (canopy_proxy)
            {
                coarse.impostor_center     = canopy_proxy->center;
                coarse.impostor_radius     = canopy_proxy->radius;
                coarse.impostor_uv_scale.x = diameter_pixels;
            }

            const uint32_t first_level = draw_cursor;
            // A refined range is always one cluster. All its levels share that box.
            const float diagonal = range.page_count ? extent.Length() : 0.0f;
            for (uint32_t j = 0; j < range.page_count; ++j)
            {
                const auto& level = plan.levels[range.page_offset + j];
                const auto& fine = level.page;
                const uint32_t selected_draw = instanced ? draw_cursor++ : draw;
                auto& selected = m_indirect_draw_data[selected_draw];
                if (instanced)
                {
                    selected = coarse;
                }
                selected.cluster_error = level.error / error_pixels;
                selected.geometry_bounds_min = range.bounds.GetMin();
                selected.geometry_bounds_extent = extent;
                selected.geometry_bounds_diag = diagonal;
                selected.geometry_first_index = fine.indices;
                selected.geometry_vertex_offset = fine.vertices;
                selected.geometry_meshlet_offset = fine.meshlets;
                selected.geometry_meshlet_count = fine.meshlet_count;
                selected.meshlet_vertex_base = fine.remaps;
                selected.meshlet_micro_base = fine.micro;
                m_indirect_renders[selected_draw] = render;
            }
            const uint32_t task_offset = c == 0 ? first_task : task_cursor;
            if (c != 0) task_cursor += batches;
            const uint32_t task_canopy = c == 0 ? base_canopy_draw : extra_canopy_draw;
            const uint32_t refinement = instanced && range.page_count ? (CULL_TASK_CLUSTER_REFINEMENT |
                ((range.page_count - 1) << CULL_TASK_LEVEL_SHIFT) | first_level) : 0u;
            WriteIndirectCullTasks(task_offset, draw, instance_count, task_canopy, refinement);
        }
    }

    inline void CommitPlanWithProxyAt(Render* render, uint32_t first_draw, uint32_t first_task, uint32_t instances,
        const ExpandedClusterPlan& plan, const ExpandedCommitSlot& slot, float diameter_pixels)
    {
        if (slot.proxy_draw == UINT32_MAX)
        {
            CommitExpandedClustersAt(render, first_draw, first_task, instances, plan, slot);
            return;
        }
        const auto* proxy = slot.proxy;
        const bool canopy = slot.canopy;
        const uint32_t index = slot.proxy_draw;
        const uint32_t base_canopy_draw  = slot.bark ? ((index + 1) | 0x80000000u) : (index + 1);
        const uint32_t extra_canopy_draw = (index + 1) | 0x80000000u;

        // Snapshot first_draw BEFORE CommitExpandedClustersAt mutates it for the proxy draw.
        auto& draw = m_indirect_draw_data[index];
        draw = m_indirect_draw_data[first_draw];
        if (slot.commit_clusters)
        {
            CommitExpandedClustersAt(render, first_draw, first_task, instances, plan, slot,
                base_canopy_draw, extra_canopy_draw, canopy ? proxy : nullptr, diameter_pixels);
        }
        else
        {
            if (canopy)
            {
                auto& target = m_indirect_draw_data[first_draw];
                target.impostor_center     = proxy->center;
                target.impostor_radius     = proxy->radius;
                target.impostor_uv_scale.x = diameter_pixels;
            }
            WriteIndirectCullTasks(first_task, first_draw, instances, base_canopy_draw);
        }
        if (canopy)
        {
            draw.flags |= (1u << 14) | 8u | 16u;
            draw.impostor_layout = GeometryParentPage::frames |
                (proxy->impostor_resolution << 8) |
                (proxy->impostor_layers << 24) |
                (proxy->baked_rgba ? 0x80000000u : 0u);
            draw.impostor_center = proxy->center;
            draw.impostor_radius = proxy->radius;
            draw.impostor_uv_min = proxy->uv_min;
            draw.impostor_uv_scale = proxy->uv_scale;
            draw.impostor_texel_offset = proxy->atlas;
        }
        draw.cluster_center = proxy->center;
        draw.cluster_radius = proxy->radius;
        draw.cluster_error = (canopy || slot.bark) ? diameter_pixels :
            (slot.tree ? std::min(diameter_pixels, 4.0f * proxy->radius / std::max(proxy->error, 1e-5f))
                  : 2.0f * GeometryErrorPixels(render) * proxy->radius / std::max(proxy->error, 1e-5f));
        draw.geometry_bounds_min = proxy->bounds.GetMin();
        draw.geometry_bounds_extent = proxy->bounds.GetSize();
        draw.geometry_bounds_diag = draw.geometry_bounds_extent.Length();
        draw.geometry_first_index = proxy->indices;
        draw.geometry_vertex_offset = slot.proxy_vertices;
        draw.geometry_meshlet_offset = proxy->meshlet;
        draw.geometry_meshlet_count = proxy->meshlet_count;
        draw.meshlet_vertex_base = proxy->remaps;
        draw.meshlet_micro_base = proxy->micro;
        draw.previous_vertex_offset = 0;
        m_indirect_renders[index] = render;
    }

    inline float GetTreeProxyCanopyPixels()
    {
        static const bool migrated = []()
        {
            const float value = canopy_pixels.GetValue();
            if (value == 420.0f || value == 120.0f || value == 110.0f || value == 35.0f)
            {
                canopy_pixels.SetValue(180.0f);
            }
            return true;
        }();
        (void)migrated;
        return canopy_pixels.GetValue();
    }

    inline void CommitExpandedClusters(Render* render, uint32_t first_draw, uint32_t first_task,
        uint32_t instance_count, uint32_t capacity, uint64_t& instance_budget, uint64_t& meshlet_budget,
        const ExpandedClusterPlan& plan)
    {
        if (plan.levels.empty())
        {
            return;
        }
        const auto base = m_indirect_draw_data[first_draw];
        const bool instanced = render->HasInstancing();
        const uint32_t batches = (instance_count + INSTANCE_CULL_BATCH_SIZE - 1) / INSTANCE_CULL_BATCH_SIZE;
        if (plan.ranges.size() + (instanced ? plan.levels.size() : 0) > capacity - m_indirect_draw_count + 1)
        {
            return;
        }
        const uint64_t extra_tasks = (plan.ranges.size() - 1) * uint64_t(batches);
        if (extra_tasks + m_cull_task_count > renderer_max_cull_tasks)
        {
            return;
        }
        if (m_cull_tasks.size() < m_cull_task_count + extra_tasks)
        {
            m_cull_tasks.resize(static_cast<size_t>(m_cull_task_count + extra_tasks));
        }
        const float error_pixels = GeometryErrorPixels(render);
        for (size_t c = 0; c < plan.ranges.size(); ++c)
        {
            const ExpandedClusterPlan::Range& range = plan.ranges[c];
            const GeometryCluster& cluster = *range.first;
            const uint32_t draw = c == 0 ? first_draw : m_indirect_draw_count++;
            auto& coarse = m_indirect_draw_data[draw];
            if (c != 0)
            {
                coarse = base;
                m_indirect_renders[draw] = render;
            }
            coarse.geometry_meshlet_offset += cluster.first_meshlet;
            coarse.geometry_meshlet_count = range.meshlet_count;
            coarse.cluster_center = range.bounds.GetCenter();
            coarse.cluster_radius = range.bounds.GetExtents().Length();
            coarse.cluster_error = cluster.error / error_pixels;
            coarse.previous_vertex_offset = 0;

            const uint32_t first_level = m_indirect_draw_count;
            uint32_t max_meshlets = range.meshlet_count;
            for (uint32_t j = 0; j < range.page_count; ++j)
            {
                const auto& level = plan.levels[range.page_offset + j];
                const auto& fine = level.page;
                const uint32_t selected_draw = instanced ? m_indirect_draw_count++ : draw;
                auto& selected = m_indirect_draw_data[selected_draw];
                if (instanced)
                {
                    selected = coarse;
                }
                selected.cluster_error = level.error / error_pixels;
                max_meshlets = std::max(max_meshlets, fine.meshlet_count);
                selected.geometry_bounds_min = cluster.bounds.GetMin();
                selected.geometry_bounds_extent = cluster.bounds.GetSize();
                selected.geometry_bounds_diag = selected.geometry_bounds_extent.Length();
                selected.geometry_first_index = fine.indices;
                selected.geometry_vertex_offset = fine.vertices;
                selected.geometry_meshlet_offset = fine.meshlets;
                selected.geometry_meshlet_count = fine.meshlet_count;
                selected.meshlet_vertex_base = fine.remaps;
                selected.meshlet_micro_base = fine.micro;
                m_indirect_renders[selected_draw] = render;
            }
            const uint32_t task_offset = c == 0 ? first_task : m_cull_task_count;
            if (c != 0) m_cull_task_count += batches;
            for (uint32_t t = 0; t < batches; ++t)
            {
                auto& task = m_cull_tasks[task_offset + t];
                task.draw_index = draw;
                task.canopy_draw = 0;
                task.last_instance = std::min((t + 1u) * INSTANCE_CULL_BATCH_SIZE, instance_count) - 1u;
                task.refinement_draw = instanced && range.page_count ? (CULL_TASK_CLUSTER_REFINEMENT |
                    ((range.page_count - 1) << CULL_TASK_LEVEL_SHIFT) | first_level) : 0u;
            }
            if (c) instance_budget += instance_count;
            meshlet_budget += uint64_t(instance_count) * (max_meshlets - range.meshlet_count);
        }
    }

    inline void ExpandGeometryClusters(Render* render, uint32_t first_draw, uint32_t first_task,
        uint32_t instance_count, uint32_t capacity, uint64_t& instance_budget, uint64_t& meshlet_budget,
        const std::vector<float>& densities)
    {
        static ExpandedClusterPlan plan;
        if (densities.empty()) return;
        const auto& clusters = render->GetMesh()->GetSubMesh(render->GetSubMeshIndex()).clusters;
        const bool instanced = render->HasInstancing();
        PrepareExpandedClusters(clusters, instanced, [&](size_t i, float& density)
        {
            density = instanced ? densities.front() : densities[i];
            return clusters[i].error * density > 1.0f;
        }, plan);
        if (!plan.requests.empty())
        {
            GeometryBuffer::MergePageRequests(plan.requests);
        }
        CommitExpandedClusters(render, first_draw, first_task, instance_count, capacity, instance_budget, meshlet_budget, plan);
    }
    inline void AttachTreeProxyDraw(Render* render, uint32_t first_draw, uint32_t first_task, uint32_t instances,
        uint32_t first_extra, uint32_t capacity)
    {
        const float diameter_pixels = GetTreeProxyCanopyPixels();
        Mesh* mesh = render->GetMesh();
        const uint32_t impostor_sub = mesh->GetImpostorSubMesh();
        const bool tree = (mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::FoliageCardClusters)) != 0;
        const uint32_t canopy_sub = impostor_sub < mesh->GetSubMeshCount() ? impostor_sub : 1u;
        const bool canopy = tree && render->GetSubMeshIndex() == canopy_sub;
        const bool bark_covered_by_impostor = tree && render->GetSubMeshIndex() != canopy_sub &&
            canopy_sub < mesh->GetSubMeshCount() && mesh->GetSubMesh(canopy_sub).parent_page && mesh->GetSubMesh(canopy_sub).parent_page->baked_rgba;
        const auto& proxy = bark_covered_by_impostor ? mesh->GetSubMesh(canopy_sub).parent_page : mesh->GetSubMesh(render->GetSubMeshIndex()).parent_page;
        if (!proxy || !render->HasInstancing() || m_indirect_draw_count >= capacity) return;
        const uint32_t vertices = proxy->uses_root_vertices ? render->GetVertexOffset() : proxy->vertices;
        if (!bark_covered_by_impostor && !GeometryBuffer::IsResident(vertices + proxy->vertex_count, proxy->indices + proxy->index_count)) return;
        const uint32_t index = m_indirect_draw_count++;
        auto& draw = m_indirect_draw_data[index];
        draw = m_indirect_draw_data[first_draw];
        if (canopy)
        {
            draw.flags |= (1u << 14) | 8u | 16u;
            draw.impostor_layout = GeometryParentPage::frames |
                (proxy->impostor_resolution << 8) |
                (proxy->impostor_layers << 24) |
                (proxy->baked_rgba ? 0x80000000u : 0u);
            draw.impostor_center = proxy->center;
            draw.impostor_radius = proxy->radius;
            draw.impostor_uv_min = proxy->uv_min;
            draw.impostor_uv_scale = proxy->uv_scale;
            draw.impostor_texel_offset = proxy->atlas;
        }
        draw.cluster_center = proxy->center;
        draw.cluster_radius = proxy->radius;
        // When the whole-tree impostor already bakes the trunk, cull the bark submesh at the exact same pixel threshold.
        draw.cluster_error = (canopy || bark_covered_by_impostor) ? diameter_pixels :
            (tree ? std::min(diameter_pixels, 4.0f * proxy->radius / std::max(proxy->error, 1e-5f))
                  : 2.0f * GeometryErrorPixels(render) * proxy->radius / std::max(proxy->error, 1e-5f));
        draw.geometry_bounds_min = proxy->bounds.GetMin();
        draw.geometry_bounds_extent = proxy->bounds.GetSize();
        draw.geometry_bounds_diag = draw.geometry_bounds_extent.Length();
        draw.geometry_first_index = proxy->indices;
        draw.geometry_vertex_offset = vertices;
        draw.geometry_meshlet_offset = proxy->meshlet;
        draw.geometry_meshlet_count = proxy->meshlet_count;
        draw.meshlet_vertex_base = proxy->remaps;
        draw.meshlet_micro_base = proxy->micro;
        draw.previous_vertex_offset = 0;
        m_indirect_renders[index] = render;
        const uint32_t batches = (instances + INSTANCE_CULL_BATCH_SIZE - 1) / INSTANCE_CULL_BATCH_SIZE;
        if (canopy)
        {
            // Tag all 3D canopy draws (and their refinement levels) with the impostor proxy bounds and
            // diameter threshold so depth_prepass can run a complementary screen-door crossfade.
            auto mark_crossfade = [&](uint32_t d_idx)
            {
                auto& target = m_indirect_draw_data[d_idx];
                target.impostor_center     = proxy->center;
                target.impostor_radius     = proxy->radius;
                target.impostor_uv_scale.x = diameter_pixels;
            };
            auto mark_task = [&](const Sb_CullTask& t)
            {
                mark_crossfade(t.draw_index);
                if ((t.refinement_draw & 0xc0000000u) == CULL_TASK_CLUSTER_REFINEMENT)
                {
                    const uint32_t rf_first = t.refinement_draw & CULL_TASK_LEVEL_MASK;
                    const uint32_t rf_count = 1u + ((t.refinement_draw >> CULL_TASK_LEVEL_SHIFT) & 15u);
                    for (uint32_t r = 0; r < rf_count; ++r)
                    {
                        mark_crossfade(rf_first + r);
                    }
                }
            };
            mark_task(m_cull_tasks[first_task]);
            for (uint32_t i = first_extra; i < m_cull_task_count; i += batches)
            {
                mark_task(m_cull_tasks[i]);
            }
        }
        // Setting bit 31 tells instance_cull to drop the instance completely once it passes the proxy threshold.
        const uint32_t base_canopy_draw = bark_covered_by_impostor ? ((index + 1) | 0x80000000u) : (index + 1);
        for (uint32_t i = first_task; i < first_task + batches; ++i) m_cull_tasks[i].canopy_draw = base_canopy_draw;
        for (uint32_t i = first_extra; i < m_cull_task_count; ++i) m_cull_tasks[i].canopy_draw = (index + 1) | 0x80000000u;
    }
}
