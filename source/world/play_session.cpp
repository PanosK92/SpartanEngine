/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "play_session.h"
#include "world.h"
#include "entity.h"
#include "components/terrain.h"
#include "components/animator.h"
#include "../geometry/mesh.h"
#include "../profiling/profiler.h"
#include "../resource/resource_cache.h"
#include "../../third_party/pugixml/pugixml.hpp"
using namespace std;
namespace spartan
{
    void PlaySession::Begin(const vector<Entity*>& entities, const WorldCallbacks& callbacks)
    {
        if (IsActive())
        {
            return;
        }

        const Stopwatch timer;
        snapshot              = make_shared<PlayState>();
        snapshot->environment = Environment::GetSettings();
        start_queue.clear();
        authored_poses.clear();
        pose_index.clear();
        deleted_authored.clear();
        authored_poses.reserve(entities.size());

        for (Entity* entity : entities)
        {
            if (!entity)
            {
                continue;
            }
            if (!entity->IsTransient())
            {
                authored_poses.push_back({ entity->GetObjectId(), { entity->GetPositionLocal(), entity->GetRotationLocal(), entity->GetScaleLocal() } });
            }
            if (entity->HasStartableComponents())
            {
                start_queue.push_back(entity);
            }
            if (auto terrain = entity->GetComponent<Terrain>())
            {
                snapshot->sculpt[entity->GetObjectId()] = terrain->GetSculptSnapshot();
            }
        }

        stable_partition(start_queue.begin(), start_queue.end(), [](Entity* entity)
        {
            for (const auto& component : entity->GetAllComponents())
            {
                if (component && component->StartsEarly())
                {
                    return true;
                }
            }
            return false;
        });

        const double capture_ms = timer.GetElapsedTimeMs();
        const Stopwatch start_timer;
        start_cursor = 0;
        phase        = Phase::Starting;

        while (start_cursor < start_queue.size())
        {
            if (Entity* entity = start_queue[start_cursor++])
            {
                entity->Start();
            }
            if (phase != Phase::Starting)
            {
                return;
            }
        }

        start_ms = start_timer.GetElapsedTimeMs();
        const size_t started_count = start_queue.size();
        start_queue.clear();
        phase = Phase::Ready;
        SP_LOG_INFO("play boot complete: capture %.2f ms (0 frames), start %.2f ms (%zu/%zu entities)", capture_ms, start_ms, started_count, entities.size());
    }

    void PlaySession::EnsurePoseLookup()
    {
        if (!pose_index.empty() || authored_poses.empty())
        {
            return;
        }
        pose_index.reserve(authored_poses.size());
        for (size_t i = 0; i < authored_poses.size(); ++i)
        {
            pose_index[authored_poses[i].id] = i;
        }
    }

    void PlaySession::CaptureDeletedAuthored(const vector<Entity*>& doomed_entities, const set<uint64_t>& doomed_ids)
    {
        if (!IsActive() || phase == Phase::Stopping || doomed_entities.empty())
        {
            return;
        }

        EnsurePoseLookup();
        for (Entity* entity : doomed_entities)
        {
            if (!entity || entity->IsTransient())
            {
                continue;
            }
            if (!pose_index.contains(entity->GetObjectId()))
            {
                continue;
            }
            Entity* parent = entity->GetParent();
            if (parent && doomed_ids.contains(parent->GetObjectId()))
            {
                continue;
            }

            // Restore pre-play local transforms on authored nodes in this doomed subtree before serializing
            vector<Entity*> subtree;
            subtree.push_back(entity);
            entity->GetDescendants(&subtree);
            for (Entity* member : subtree)
            {
                if (!member)
                {
                    continue;
                }
                if (auto it = pose_index.find(member->GetObjectId()); it != pose_index.end())
                {
                    const Pose& pose = authored_poses[it->second].pose;
                    member->SetPositionLocal(pose.position);
                    member->SetRotationLocal(pose.rotation);
                    member->SetScaleLocal(pose.scale);
                }
            }

            DeletedSubtree entry;
            entry.parent_id = parent ? parent->GetObjectId() : 0;
            entry.document  = make_unique<pugi::xml_document>();
            pugi::xml_node node = entry.document->append_child("Entity");
            entity->Save(node);
            deleted_authored.push_back(std::move(entry));
        }
    }

    void PlaySession::Stop(const WorldCallbacks& callbacks)
    {
        if (!IsActive() || phase == Phase::Stopping)
        {
            return;
        }
        phase = Phase::Stopping;
        const Stopwatch timer;
        if (callbacks.stop_play)
        {
            SP_PROFILE_CPU_START("play_stop_systems");
            callbacks.stop_play();
            SP_PROFILE_CPU_END();
        }
        StopFast();
        Environment::SetSettings(snapshot->environment);
        Reset();
        SP_LOG_INFO("play stop complete: %.2f ms", timer.GetElapsedTimeMs());
    }

    // Restores transforms, stops play components, restores any terrain sculpt edits or
    // deleted authored subtrees, and removes play-spawned entities without reloading the world.
    bool PlaySession::StopFast()
    {
        SP_PROFILE_CPU_START("play_stop_components");
        const vector<Entity*> entities = World::GetEntities();
        for (Entity* entity : entities)
        {
            if (entity)
            {
                entity->Stop();
            }
        }

        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("play_restore_poses");
        for (const auto& [id, sculpt] : snapshot->sculpt)
        {
            Entity* entity   = World::GetEntityById(id);
            Terrain* terrain = entity ? entity->GetComponent<Terrain>() : nullptr;
            if (terrain && sculpt && terrain->GetSculptSnapshot() != sculpt)
            {
                terrain->RestoreSculptLayer(*sculpt);
            }
        }

        // Re-create any authored subtrees deleted during play (in reverse deletion order so parents precede children)
        if (!deleted_authored.empty())
        {
            for (auto it = deleted_authored.rbegin(); it != deleted_authored.rend(); ++it)
            {
                pugi::xml_node node = it->document->child("Entity");
                if (!node)
                {
                    continue;
                }
                Entity* restored = World::CreateEntity();
                restored->Load(node, true);
                if (it->parent_id != 0)
                {
                    if (Entity* parent = World::GetEntityById(it->parent_id))
                    {
                        restored->SetParent(parent);
                    }
                }
            }
            World::ProcessPendingAdditions();
        }

        // Publication preserves order. Transient spawns and removals leave
        // the authored IDs in sequence, so avoid a hash table in that case.
        size_t matched = 0;
        const auto& live = World::GetEntities();
        for (Entity* entity : live)
        {
            if (matched == authored_poses.size()) break;
            if (entity && entity->GetObjectId() == authored_poses[matched].id)
                ++matched;
        }
        const bool ordered = matched == authored_poses.size();
        if (!ordered) EnsurePoseLookup();
        size_t cursor = 0;
        auto original_pose = [&](uint64_t id) -> const Pose*
        {
            if (ordered)
                return cursor < authored_poses.size() && authored_poses[cursor].id == id ? &authored_poses[cursor++].pose : nullptr;
            auto it = pose_index.find(id);
            return it != pose_index.end() ? &authored_poses[it->second].pose : nullptr;
        };

        auto has_transient_ancestor = [](Entity* entity) -> bool
        {
            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (current->IsTransient())
                {
                    return true;
                }
            }
            return false;
        };

        unordered_set<Entity*> spawned;
        vector<Animator*> animators;
        for (Entity* entity : live)
        {
            if (!entity)
            {
                continue;
            }
            if (const Pose* pose = original_pose(entity->GetObjectId()))
            {
                entity->SetPositionLocal(pose->position);
                entity->SetRotationLocal(pose->rotation);
                entity->SetScaleLocal(pose->scale);
            }
            else if (!has_transient_ancestor(entity) && !entity->HasPrefabData() && !entity->IsPrefabOwned())
            {
                spawned.insert(entity);
            }
            if (Animator* animator = entity->GetComponent<Animator>())
                animators.push_back(animator);
        }

        // Only walk cached templates when something might actually be removed.
        if (!spawned.empty())
        {
            for (const auto& resource : ResourceCache::GetByType(ResourceType::Mesh))
            {
                const auto mesh = static_pointer_cast<Mesh>(resource);
                if (Entity* root = mesh ? mesh->GetRootEntity() : nullptr)
                {
                    spawned.erase(root);
                    vector<Entity*> descendants;
                    root->GetDescendants(&descendants);
                    for (Entity* child : descendants) spawned.erase(child);
                    if (spawned.empty()) break;
                }
            }
        }

        // Re-bind after restoring all bone transforms.
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("play_restore_animators");
        for (Animator* animator : animators) animator->ApplyBindPose();
        SP_PROFILE_CPU_END();

        // removal takes the descendants too, so only the topmost spawned entity is removed
        for (Entity* entity : spawned)
        {
            if (!spawned.contains(entity->GetParent()))
            {
                World::RemoveEntity(entity);
            }
        }
        SP_LOG_INFO("play stop: restored %zu poses, %zu deleted subtrees, removed %zu play spawned entities", authored_poses.size(), deleted_authored.size(), spawned.size());
        return true;
    }

    void PlaySession::Tick()
    {
    }

    void PlaySession::Reset()
    {
        snapshot.reset();
        authored_poses.clear();
        pose_index.clear();
        deleted_authored.clear();
        start_queue.clear();
        start_cursor = 0;
        start_ms     = 0.0;
        phase        = Phase::Idle;
    }

    void PlaySession::CancelStarts(const set<uint64_t>& ids)
    {
        for (Entity*& entity : start_queue)
        {
            if (entity && ids.contains(entity->GetObjectId()))
            {
                entity = nullptr;
            }
        }
    }
}
