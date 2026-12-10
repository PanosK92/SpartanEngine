/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "WorldPreparation.h"
#include "World.h"
#include "Entity.h"
#include "components/Render.h"
#include "components/Physics.h"
#include "components/Text3D.h"
#include "../core/ProgressTracker.h"
using namespace std;
namespace spartan
{
    bool WorldPreparation::Tick(const vector<Entity*>& entities, const ProgressTask& progress,
                                bool (*prepare)(const vector<Entity*>&, const ProgressTask&), void (*commit_removals)())
    {
        if (stage == Stage::Idle) return false;
        if (stage == Stage::Ready) return true;
        if (stage == Stage::Preparing)
        {
            if (prepare && !prepare(entities, progress)) return false;
            stage = Stage::Components;
            commit_removals();

            // Pre-warm independent heavy preparation work in parallel before the main-thread component pass:
            // 1) cached 3D text geometry + meshlets, 2) render AABBs, 3) PhysX triangle/convex collision meshes.
            vector<Text3D*> text_items;
            vector<Render*> render_items;
            vector<Physics*> physics_items;
            for (Entity* entity : entities)
            {
                if (!entity || !entity->GetActive()) continue;
                if (Text3D* text = entity->GetComponent<Text3D>(); text && text->IsDirty()) text_items.push_back(text);
                if (Render* render = entity->GetComponent<Render>()) render_items.push_back(render);
                if (Physics* physics = entity->GetComponent<Physics>()) physics_items.push_back(physics);
            }
            if (text_items.size() >= 2)
            {
                progress.SetDetail("Preparing 3D text geometry");
                Text3D::PrewarmBatch(text_items);
            }
            if (!render_items.empty())
            {
                progress.SetDetail("Computing scene bounds");
                Render::RefreshBounds(render_items);
            }
            if (physics_items.size() >= 2)
            {
                progress.SetDetail("Preparing collision meshes");
                Physics::PrewarmMeshes(physics_items);
            }
        }
        // Complete model preloads and bake navigation before editor entry. Live agents
        // still spawn in play mode; a failed asset must not wedge the loading screen.
        const Stopwatch slice;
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
            if (slice.GetElapsedTimeMs() >= 250.0f) return false;
        }
        World::ProcessPendingAdditions();
        if (cursor < entities.size()) return false;
        stage = Stage::Ready;
        return true;
    }
}
