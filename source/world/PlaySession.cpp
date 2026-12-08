/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "PlaySession.h"
#include "World.h"
#include "Entity.h"
#include "components/Terrain.h"
#include "components/Animator.h"
#include "../io/pugixml.hpp"
using namespace std;
namespace spartan
{
    void PlaySession::Begin(const vector<Entity*>& entities, const WorldCallbacks& callbacks)
    {
        if (IsActive()) return;
        snapshot = make_shared<PlayState>();
        snapshot->document = make_shared<pugi::xml_document>();
        snapshot->environment = Environment::GetSettings();
        auto world = snapshot->document->append_child("World");
        auto entities_node = world.append_child("Entities");
        if (callbacks.save) callbacks.save(world);
        capture_stack.clear();
        capture_children.clear();
        start_queue.clear();
        poses.clear();
        poses.reserve(entities.size());
        vector<Entity*> roots;
        for (Entity* entity : entities)
        {
            if (!entity->IsTransient()) poses[entity->GetObjectId()] = { entity->GetPositionLocal(), entity->GetRotationLocal(), entity->GetScaleLocal() };
            if (!entity->IsTransient() && !entity->GetParent()) roots.push_back(entity);
            if (entity->HasStartableComponents()) start_queue.push_back(entity);
            if (auto terrain = entity->GetComponent<Terrain>()) snapshot->sculpt[entity->GetObjectId()] = terrain->GetSculptSnapshot();
        }
        // push roots in reverse so stack pop preserves document order
        capture_stack.reserve(roots.size());
        pugi::xml_node_struct* root_parent = entities_node.internal_object();
        for (auto it = roots.rbegin(); it != roots.rend(); ++it)
        {
            capture_stack.push_back({ *it, root_parent });
        }
        stable_partition(start_queue.begin(), start_queue.end(), [](Entity* entity)
        {
            for (const auto& component : entity->GetAllComponents())
                if (component && component->StartsEarly()) return true;
            return false;
        });
        start_cursor = 0;
        capture_ms = start_ms = 0.0;
        capture_frames = 0;
        phase = Phase::Capturing;
    }

    void PlaySession::Stop(const WorldCallbacks& callbacks)
    {
        if (!IsActive() || phase == Phase::Stopping) return;
        // No Start callback ran during capture, so an incomplete snapshot is never restored.
        if (phase == Phase::Capturing)
        {
            Environment::SetSettings(snapshot->environment);
            Reset();
            return;
        }
        phase = Phase::Stopping;
        if (callbacks.stop_play) callbacks.stop_play();
        if (StopFast())
        {
            Environment::SetSettings(snapshot->environment);
            Reset();
            return;
        }
        SP_LOG_INFO("play stop: authored entities were deleted or terrain was sculpted, reloading the edit scene");
        auto authored = std::move(snapshot); // ClearScene resets this PlaySession.
        World::RestorePlayState(authored);
    }

    // transforms, component Stop and play-spawned entities cover what play changes, a full
    // reload is only needed when authored entities are gone or the terrain sculpt changed
    bool PlaySession::StopFast()
    {
        const vector<Entity*> entities = World::GetEntities();
        unordered_set<uint64_t> live;
        live.reserve(entities.size());
        for (Entity* entity : entities)
        {
            if (entity) live.insert(entity->GetObjectId());
        }
        for (const auto& [id, pose] : poses)
        {
            if (!live.contains(id)) return false;
        }
        for (const auto& [id, sculpt] : snapshot->sculpt)
        {
            Entity* entity = World::GetEntityById(id);
            Terrain* terrain = entity ? entity->GetComponent<Terrain>() : nullptr;
            if (!terrain || terrain->GetSculptSnapshot() != sculpt) return false;
        }

        for (Entity* entity : entities)
        {
            if (entity) entity->Stop();
        }

        unordered_set<Entity*> spawned;
        for (Entity* entity : World::GetEntities())
        {
            if (auto it = poses.find(entity->GetObjectId()); it != poses.end())
            {
                entity->SetPositionLocal(it->second.position);
                entity->SetRotationLocal(it->second.rotation);
                entity->SetScaleLocal(it->second.scale);
            }
            // transient entities are owned by their component, prefab entities are rebuilt by their owner
            else if (!entity->IsTransient() && !entity->HasPrefabData() && !entity->IsPrefabOwned())
            {
                spawned.insert(entity);
            }
        }

        // the pose restore puts bones back at mid-play values, re-bind so skinned meshes leave play at rest
        for (Entity* entity : World::GetEntities())
        {
            if (Animator* animator = entity->GetComponent<Animator>()) animator->ApplyBindPose();
        }

        // removal takes the descendants too, so only the topmost spawned entity is removed
        for (Entity* entity : spawned)
        {
            if (!spawned.contains(entity->GetParent())) World::RemoveEntity(entity);
        }
        SP_LOG_INFO("play stop: restored %zu poses, removed %zu play spawned entities", poses.size(), spawned.size());
        return true;
    }

    void PlaySession::Tick()
    {
        if (!IsStarting()) return;
        const Stopwatch timer;
        if (phase == Phase::Capturing)
        {
            ++capture_frames;
            uint32_t saved = 0;
            while (!capture_stack.empty())
            {
                const CaptureItem item = capture_stack.back();
                capture_stack.pop_back();
                if (item.entity)
                {
                    pugi::xml_node parent_node(item.parent_node);
                    pugi::xml_node node = parent_node.append_child("Entity");
                    capture_children.clear();
                    item.entity->SaveSelf(node, capture_children);
                    pugi::xml_node_struct* node_ptr = node.internal_object();
                    for (auto it = capture_children.rbegin(); it != capture_children.rend(); ++it)
                    {
                        capture_stack.push_back({ *it, node_ptr });
                    }
                    if ((++saved & 15u) == 0 && timer.GetElapsedTimeMs() >= start_budget_ms)
                    {
                        capture_ms += timer.GetElapsedTimeMs();
                        return;
                    }
                }
            }
            capture_ms += timer.GetElapsedTimeMs();
            capture_children.clear();
            phase = Phase::Starting;
        }
        const Stopwatch start_timer;
        while (start_cursor < start_queue.size())
        {
            if (Entity* entity = start_queue[start_cursor++]) entity->Start();
            if (phase != Phase::Starting) return;
            if (timer.GetElapsedTimeMs() >= start_budget_ms)
            {
                start_ms += start_timer.GetElapsedTimeMs();
                return;
            }
        }
        start_ms += start_timer.GetElapsedTimeMs();
        const size_t started_count = start_queue.size();
        start_queue.clear();
        phase = Phase::Ready;
        SP_LOG_INFO("play boot complete: capture %.2f ms (%u frames), start %.2f ms (%zu/%zu entities)",
            capture_ms, capture_frames, start_ms, started_count, World::GetEntities().size());
    }

    void PlaySession::Reset()
    {
        snapshot.reset();
        poses.clear();
        capture_stack.clear();
        capture_children.clear();
        start_queue.clear();
        start_cursor = 0;
        capture_ms = start_ms = 0.0;
        capture_frames = 0;
        phase = Phase::Idle;
    }

    void PlaySession::CancelStarts(const set<uint64_t>& ids)
    {
        for (Entity*& entity : start_queue)
            if (entity && ids.contains(entity->GetObjectId())) entity = nullptr;
        for (CaptureItem& item : capture_stack)
            if (item.entity && ids.contains(item.entity->GetObjectId())) item.entity = nullptr;
    }
}
