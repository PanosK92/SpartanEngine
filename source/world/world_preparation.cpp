/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "world_preparation.h"
#include "world.h"
#include "entity.h"
#include "components/render.h"
#include "components/physics.h"
#include "components/text3d.h"
#include "../core/progress_tracker.h"
#include <algorithm>
#include <type_traits>
using namespace std;
namespace spartan
{
    bool WorldPreparation::Tick(const vector<Entity*>& entities, const ProgressTask& progress,
                                bool (*prepare)(const vector<Entity*>&, const ProgressTask&), void (*commit_removals)())
    {
        if (stage == Stage::Idle) return false;
        if (stage == Stage::Ready) return true;
        constexpr float slice_ms = 24.0f;
        const Stopwatch slice;
        if (stage == Stage::Preparing)
        {
            if (prepare && !prepare(entities, progress)) return false;
            commit_removals();
            SP_LOG_INFO("World preparation: landscape and population ready at %.2f ms", ElapsedMs());
            stage = Stage::Text;
            if (slice.GetElapsedTimeMs() >= slice_ms) return false;
        }

        // Keep the passes ordered. Each batch joins its workers before returning to the
        // editor, so a reset between ticks never leaves workers or component pointers alive.
        auto prewarm = [&]<typename T, typename... Args>(Stage next, const char* detail, size_t limit,
                                                         void (*run)(const vector<T*>&, Args&...), Args&... args)
        {
            vector<T*> items;
            items.reserve(limit);
            while (cursor < entities.size())
            {
                // Bound the scan as well as the work for sparse component types.
                const size_t begin = cursor;
                const size_t end = min(cursor + 4096, entities.size());
                while (cursor < end && items.size() < limit)
                {
                    Entity* entity = entities[cursor++];
                    if (!entity || !entity->GetActive()) continue;
                    T* item = entity->GetComponent<T>();
                    if (!item) continue;
                    if constexpr (is_same_v<T, Text3D>)
                    {
                        if (!item->IsDirty()) continue;
                    }
                    items.push_back(item);
                }
                if (!items.empty())
                {
                    progress.SetDetail(string(detail) + " (" + to_string(begin * 100 / entities.size()) + "%)");
                    run(items, args...);
                    items.clear();
                }
                if (slice.GetElapsedTimeMs() >= slice_ms) return false;
            }
            cursor = 0;
            stage = next;
            SP_LOG_INFO("World preparation: %s complete at %.2f ms", detail, ElapsedMs());
            return true;
        };
        if (stage == Stage::Text && !prewarm(Stage::Bounds, "Preparing 3D text geometry", 128, Text3D::PrewarmBatch)) return false;
        if (stage == Stage::Bounds && !prewarm(Stage::Collision, "Computing scene bounds", 512, Render::RefreshBounds)) return false;
        // Keep enough independent mesh cooks in flight for a full worker pool,
        // even where most entities in the batch have no eligible shape.
        if (stage == Stage::Collision)
        {
            if (!prewarm(Stage::Components, "Preparing collision meshes", 1024, Physics::PrewarmMeshes, collision)) return false;
            Physics::FinishPrewarm(collision);
        }

        // Complete model preloads and bake navigation before editor entry. Live agents
        // still spawn in play mode; a failed asset must not wedge the loading screen.
        while (cursor < entities.size())
        {
            Entity* entity = entities[cursor];
            if ((cursor & 255u) == 0)
            {
                progress.SetDetail("Preparing scene: " + entity->GetObjectName());
            }
            if (entity->GetActive())
            {
                for (const auto& component : entity->GetAllComponents())
                    if (component) component->PrepareGeometry();
                if (Render* render = entity->GetComponent<Render>()) render->Tick();
                for (const auto& component : entity->GetAllComponents())
                    if (component && !component->PrepareWorld()) return false;
            }
            ++cursor;
            if (slice.GetElapsedTimeMs() >= slice_ms) return false;
        }
        World::ProcessPendingAdditions();
        if (cursor < entities.size()) return false;
        stage = Stage::Ready;
        SP_LOG_INFO("World preparation: component setup complete at %.2f ms", ElapsedMs());
        return true;
    }
}
