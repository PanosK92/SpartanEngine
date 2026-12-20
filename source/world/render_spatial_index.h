/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
*/
#pragma once

#include "components/render.h"
#include "components/camera.h"
#include "entity.h"
#include "../core/thread_pool.h"
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spartan
{
    // Persistent world-space BVH. Ownership stays with World; Update before using
    // it after membership changes. Dirty leaves refit only their ancestor chains.
    // This is a visibility index, never a physics or gameplay activation policy.
    class RenderSpatialIndex
    {
        static constexpr uint32_t loose = UINT32_MAX; // leaf node of a static render added after the build

        struct Node
        {
            math::BoundingBox bounds;
            uint32_t begin = 0, end = 0, left = 0, right = 0, parent = UINT32_MAX;
        };
        struct Leaf
        {
            uint32_t node = 0;
            uint64_t id   = 0; // a recycled component address must not pass as the indexed render
            const RenderSceneData* data = nullptr; // compared, never read, the component may be gone
            uint32_t slot = 0; // index into loose_entries when node is loose
        };
        std::vector<Node> nodes;
        std::vector<const RenderSceneData*> entries; // null once removed, the tree keeps its shape
        std::vector<Render*> entry_renders;          // pointer values only, finds a removed entry without reading it
        std::vector<const RenderSceneData*> loose_entries;
        std::vector<Render*> loose_renders;
        std::vector<const RenderSceneData*> moving;
        std::unordered_map<Render*, Leaf> leaves;
        std::unordered_set<const RenderSceneData*> static_members;
        std::unordered_set<const RenderSceneData*> moving_members;
        uint32_t tombstones = 0;
        // the source as of the last Build or Update, the next one walks it in step to find what changed
        std::vector<const RenderSceneData*> previous;
        std::vector<Render*> previous_renders;
        std::vector<uint64_t> previous_ids;
        std::vector<uint8_t> previous_dynamic;
        // reusable scratch buffers so Update avoids per-call 60k-element heap allocations
        std::vector<uint8_t> scratch_state;
        std::vector<Render*> scratch_renders;
        std::vector<uint64_t> scratch_ids;
        std::vector<size_t> scratch_skipped;
        std::unordered_set<const RenderSceneData*> scratch_seen;
        std::vector<const RenderSceneData*> scratch_next_moving;
        struct alignas(64) QueryBatch
        {
            uint32_t root;
            std::vector<const RenderSceneData*> hits;
        };
        std::vector<QueryBatch> query_batches;

        static math::BoundingBox Bounds(const RenderSceneData& data)
        {
            const auto& box = data.bounding_box;
            // Invalid/unbounded geometry must never poison finite sibling bounds.
            return box.GetMin().IsFinite() && box.GetMax().IsFinite() ? box : math::BoundingBox::Infinite;
        }
        math::BoundingBox LeafBounds(const Node& node) const
        {
            bool any = false;
            math::BoundingBox box;
            for (uint32_t i = node.begin; i < node.end; ++i)
            {
                if (!entries[i]) continue;
                if (any) box.Merge(Bounds(*entries[i]));
                else box = Bounds(*entries[i]);
                any = true;
            }
            // an emptied leaf keeps its last bounds, a stale box only costs a wasted visit
            return any ? box : node.bounds;
        }
        void RemoveLeaf(Render* render, const Leaf& leaf)
        {
            static_members.erase(leaf.data);
            if (leaf.node == loose)
            {
                const uint32_t last = static_cast<uint32_t>(loose_entries.size()) - 1;
                if (leaf.slot != last)
                {
                    loose_entries[leaf.slot] = loose_entries[last];
                    loose_renders[leaf.slot] = loose_renders[last];
                    leaves[loose_renders[leaf.slot]].slot = leaf.slot;
                }
                loose_entries.pop_back();
                loose_renders.pop_back();
                return;
            }

            const Node& node = nodes[leaf.node];
            for (uint32_t i = node.begin; i < node.end; ++i)
            {
                if (entry_renders[i] == render && entries[i])
                {
                    entries[i] = nullptr;
                    ++tombstones;
                    break;
                }
            }
        }
        void AddLoose(const RenderSceneData* data)
        {
            Render* render = data->render;
            render->SetSpatiallyDynamic(false);
            leaves[render] = {loose, render->GetObjectId(), data, static_cast<uint32_t>(loose_entries.size())};
            loose_entries.push_back(data);
            loose_renders.push_back(render);
            static_members.insert(data);
        }
        uint32_t BuildNode(uint32_t begin, uint32_t end, uint32_t parent)
        {
            const uint32_t id = static_cast<uint32_t>(nodes.size());
            nodes.push_back({{}, begin, end, 0, 0, parent});
            nodes[id].bounds = LeafBounds(nodes[id]);
            if (end - begin <= 8)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    Render* render   = entries[i]->render;
                    entry_renders[i] = render;
                    leaves[render]   = {id, render->GetObjectId(), entries[i], 0};
                }
                return id;
            }
            const auto size = nodes[id].bounds.GetSize();
            const int axis = size.x >= size.y && size.x >= size.z ? 0 : (size.y >= size.z ? 1 : 2);
            auto coordinate = [axis](const RenderSceneData* data)
            {
                const auto center = Bounds(*data).GetCenter();
                return axis == 0 ? center.x : (axis == 1 ? center.y : center.z);
            };
            const uint32_t middle = begin + (end - begin) / 2;
            std::nth_element(entries.begin() + begin, entries.begin() + middle, entries.begin() + end,
                [&](auto* a, auto* b) { return coordinate(a) < coordinate(b); });
            const uint32_t left = BuildNode(begin, middle, id);
            const uint32_t right = BuildNode(middle, end, id);
            nodes[id].left = left;
            nodes[id].right = right;
            return id;
        }
        void QueryNode(uint32_t id, Camera* camera, std::vector<const RenderSceneData*>& result) const
        {
            const Node& node = nodes[id];
            if (camera && !camera->IsInViewFrustum(node.bounds)) return;
            if (node.left)
            {
                QueryNode(node.left, camera, result);
                QueryNode(node.right, camera, result);
            }
            else
                for (uint32_t i = node.begin; i < node.end; ++i)
                    if (entries[i]) result.push_back(entries[i]);
        }
        // Cull the upper levels once. Each surviving subtree has a contiguous
        // output range, so merging in traversal order preserves the serial result.
        void CollectSubtrees(uint32_t id, Camera* camera, uint32_t& count)
        {
            const Node& node = nodes[id];
            if (node.end - node.begin <= 1024)
            {
                if (count == query_batches.size()) query_batches.emplace_back();
                query_batches[count++].root = id;
                return;
            }
            if (!camera->IsInViewFrustum(node.bounds)) return;
            CollectSubtrees(node.left, camera, count);
            CollectSubtrees(node.right, camera, count);
        }
        bool CanRetainTree() const
        {
            return tombstones + loose_entries.size() <= std::max<size_t>(256, entries.size() / 4);
        }

    public:
        void Build(const std::vector<const RenderSceneData*>& source)
        {
            nodes.clear(); leaves.clear(); entries.clear(); entry_renders.clear(); moving.clear();
            loose_entries.clear(); loose_renders.clear();
            static_members.clear(); moving_members.clear();
            tombstones = 0;
            previous = source;
            previous_renders.resize(source.size());
            previous_ids.resize(source.size());
            previous_dynamic.resize(source.size());
            for (size_t i = 0; i < source.size(); ++i)
            {
                const RenderSceneData* data = source[i];
                const bool dynamic = data->entity->IsDynamic();
                data->render->SetSpatiallyDynamic(dynamic);
                if (dynamic) moving.push_back(data);
                else entries.push_back(data);
                previous_renders[i] = data->render;
                previous_ids[i]     = data->render->GetObjectId();
                previous_dynamic[i] = dynamic ? 1 : 0;
            }
            nodes.reserve(source.size()); leaves.reserve(source.size());
            entry_renders.resize(entries.size());
            static_members.reserve(entries.size());
            static_members.insert(entries.begin(), entries.end());
            moving_members.insert(moving.begin(), moving.end());
            if (!entries.empty()) BuildNode(0, static_cast<uint32_t>(entries.size()), UINT32_MAX);
        }
        // Terrain publishes new renders at the end and records erasures in
        // order. Replay the same edits on the snapshot without reclassifying
        // unrelated moving entities. Removed components may already be gone.
        bool UpdateTerrain(const std::vector<const RenderSceneData*>& source, const std::vector<size_t>& removed)
        {
            for (size_t i : removed)
            {
                if (i >= previous.size() || previous_dynamic[i]) return false;
                auto leaf = leaves.find(previous_renders[i]);
                if (leaf == leaves.end() || leaf->second.id != previous_ids[i]) return false;
                RemoveLeaf(leaf->first, leaf->second);
                leaves.erase(leaf);
                previous.erase(previous.begin() + i);
                previous_ids.erase(previous_ids.begin() + i);
                previous_renders.erase(previous_renders.begin() + i);
                previous_dynamic.erase(previous_dynamic.begin() + i);
            }

            if (previous.size() > source.size()) return false;
            for (size_t i = previous.size(); i < source.size(); ++i)
            {
                const RenderSceneData* data = source[i];
                if (data->entity->IsDynamic()) return false;
                data->render->UpdateAabb();
                AddLoose(data);
                previous.push_back(data);
                previous_ids.push_back(data->render->GetObjectId());
                previous_renders.push_back(data->render);
                previous_dynamic.push_back(0);
            }
            return CanRetainTree();
        }

        // Applies a membership change without rebuilding the tree: removed static renders leave
        // a hole, new ones join a loose list that is culled one by one. Renders that joined are
        // written to added, their bounds have never been computed. Returns false when the holes
        // and the loose list have grown enough that a Build is the cheaper option.
        bool Update(const std::vector<const RenderSceneData*>& source, const std::vector<uint64_t>& ids, std::vector<Render*>& added)
        {
            added.clear();
            if (nodes.empty() && loose_entries.empty()) return false;

            // Static collision streaming frequently republishes the same render list.
            // Compare contiguous snapshots before chasing pointers across the scene.
            // As below, only moving entries need their classification checked again.
            if (source == previous && ids == previous_ids)
            {
                // A handful of vehicles can own thousands of moving parts.
                // Recheck their current parent chains without walking static entries.
                std::atomic<bool> unchanged{true};
                auto check = [&](uint32_t begin, uint32_t end)
                {
                    for (uint32_t i = begin; i < end; ++i)
                    {
                        if (!moving[i]->entity->IsDynamic())
                        {
                            unchanged.store(false, std::memory_order_relaxed);
                            break;
                        }
                    }
                };
                const auto size = static_cast<uint32_t>(moving.size());
                if (size >= 512) ThreadPool::ParallelLoop(check, size);
                else check(0, size);
                if (unchanged.load(std::memory_order_relaxed)) return CanRetainTree();
            }

            // the world keeps entity order, removals close up and additions append, so the two lists match
            // in step except where something changed, only those entries pay for a lookup
            enum : uint8_t { known_static, known_moving, unknown };
            scratch_state.assign(source.size(), unknown);
            scratch_renders.resize(source.size());
            scratch_ids.resize(source.size());
            scratch_skipped.clear();
            scratch_seen.clear();
            size_t j = 0;
            for (size_t i = 0; i < source.size(); ++i)
            {
                const RenderSceneData* data = source[i];
                const uint64_t id = scratch_ids[i] = ids[i];
                if (j < previous.size() && previous[j] == data && previous_ids[j] == id)
                {
                    scratch_renders[i] = previous_renders[j];
                    scratch_state[i] = previous_dynamic[j] ? known_moving : known_static;
                    ++j;
                    continue;
                }

                scratch_renders[i] = data->render;
                const auto found = leaves.find(data->render);
                if (found != leaves.end() && found->second.id == id && found->second.data == data) scratch_state[i] = known_static;
                else if (moving_members.count(data)) scratch_state[i] = known_moving;
                else continue;

                scratch_seen.insert(data);
                while (j < previous.size() && !(previous[j] == data && previous_ids[j] == id)) scratch_skipped.push_back(j++);
                if (j < previous.size()) ++j;
            }
            while (j < previous.size()) scratch_skipped.push_back(j++);

            // a skipped entry that never showed up again left, a recycled address is removed before it is re-added
            for (const size_t k : scratch_skipped)
            {
                if (previous_dynamic[k] || scratch_seen.count(previous[k])) continue;
                const auto found = leaves.find(previous_renders[k]);
                if (found == leaves.end() || found->second.id != previous_ids[k] || found->second.data != previous[k]) continue;
                RemoveLeaf(previous_renders[k], found->second);
                leaves.erase(found);
            }

            // A car can own hundreds of separate renders. Check their parent
            // chains in parallel, then publish the results in source order.
            previous_dynamic.resize(source.size());
            auto classify = [&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    previous_dynamic[i] = scratch_state[i] != known_static && source[i]->entity->IsDynamic();
                }
            };
            const uint32_t count = static_cast<uint32_t>(source.size());
            if (moving.size() >= 512 && count > 0)
                ThreadPool::ParallelLoop(classify, count);
            else
                classify(0, count);

            scratch_next_moving.clear();
            for (size_t i = 0; i < source.size(); ++i)
            {
                const RenderSceneData* data = source[i];
                if (scratch_state[i] == known_static) continue;
                if (previous_dynamic[i])
                {
                    data->render->SetSpatiallyDynamic(true);
                    scratch_next_moving.push_back(data);
                    continue;
                }

                AddLoose(data);
                added.push_back(data->render);
            }

            if (moving != scratch_next_moving)
            {
                moving.swap(scratch_next_moving);
                moving_members.clear();
                moving_members.insert(moving.begin(), moving.end());
            }

            previous = source;
            previous_renders.swap(scratch_renders);
            previous_ids.swap(scratch_ids);

            return CanRetainTree();
        }
        // Pointer-only lookups, safe for borrowed pointers whose component may be gone.
        bool IsStatic(Render* render) const { return leaves.find(render) != leaves.end(); }
        bool Contains(const RenderSceneData* data) const { return static_members.count(data) || moving_members.count(data); }
        void Refit(Render* render)
        {
            const auto found = leaves.find(render);
            // loose renders are culled with their live bounds
            if (found == leaves.end() || found->second.node == loose) return;
            uint32_t id = found->second.node;
            auto bounds = LeafBounds(nodes[id]);
            while (true)
            {
                Node& node = nodes[id];
                if (node.bounds == bounds) break;
                node.bounds = bounds;
                if (node.parent == UINT32_MAX) break;
                id = node.parent;
                bounds = nodes[nodes[id].left].bounds;
                bounds.Merge(nodes[nodes[id].right].bounds);
            }
        }
        void Query(Camera* camera, std::vector<const RenderSceneData*>& result)
        {
            result.clear();
            if (camera && entries.size() >= 16384 && ThreadPool::GetThreadCount() > 1)
            {
                uint32_t count = 0;
                CollectSubtrees(0, camera, count);
                if (count >= 4)
                {
                    ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                    {
                        for (uint32_t i = begin; i < end; ++i)
                        {
                            auto& batch = query_batches[i];
                            batch.hits.clear();
                            QueryNode(batch.root, camera, batch.hits);
                        }
                    }, count);
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        const auto& hits = query_batches[i].hits;
                        result.insert(result.end(), hits.begin(), hits.end());
                    }
                }
                else
                    for (uint32_t i = 0; i < count; ++i) QueryNode(query_batches[i].root, camera, result);
            }
            else if (!nodes.empty())
                QueryNode(0, camera, result);
            for (auto* data : loose_entries)
            {
                if (!camera || camera->IsInViewFrustum(Bounds(*data))) result.push_back(data);
            }
            result.insert(result.end(), moving.begin(), moving.end());
        }
    };
}
