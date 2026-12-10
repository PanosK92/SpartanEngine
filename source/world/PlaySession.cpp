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
#include "../geometry/Mesh.h"
#include "../resource/ResourceCache.h"
#include "../io/pugixml.hpp"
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
        if (callbacks.stop_play)
        {
            callbacks.stop_play();
        }
        StopFast();
        Environment::SetSettings(snapshot->environment);
        Reset();
    }

    // Restores transforms, stops play components, restores any terrain sculpt edits or
    // deleted authored subtrees, and removes play-spawned entities without reloading the world.
    bool PlaySession::StopFast()
    {
        const vector<Entity*> entities = World::GetEntities();
        for (Entity* entity : entities)
        {
            if (entity)
            {
                entity->Stop();
            }
        }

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

        // keep cached mesh cloning templates alive across play sessions
        unordered_set<Entity*> protected_templates;
        for (const auto& resource : ResourceCache::GetByType(ResourceType::Mesh))
        {
            const auto mesh = static_pointer_cast<Mesh>(resource);
            if (Entity* root = mesh ? mesh->GetRootEntity() : nullptr)
            {
                protected_templates.insert(root);
                vector<Entity*> descendants;
                root->GetDescendants(&descendants);
                protected_templates.insert(descendants.begin(), descendants.end());
            }
        }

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

        EnsurePoseLookup();
        unordered_set<Entity*> spawned;
        for (Entity* entity : World::GetEntities())
        {
            if (!entity)
            {
                continue;
            }
            if (auto it = pose_index.find(entity->GetObjectId()); it != pose_index.end())
            {
                const Pose& pose = authored_poses[it->second].pose;
                entity->SetPositionLocal(pose.position);
                entity->SetRotationLocal(pose.rotation);
                entity->SetScaleLocal(pose.scale);
            }
            // transient subtrees, cached mesh templates and prefab hierarchies are owned outside play-spawn cleanup
            else if (!has_transient_ancestor(entity) && !protected_templates.contains(entity) && !entity->HasPrefabData() && !entity->IsPrefabOwned())
            {
                spawned.insert(entity);
            }
        }

        // the pose restore puts bones back at mid-play values, re-bind so skinned meshes leave play at rest
        for (Entity* entity : World::GetEntities())
        {
            if (Animator* animator = entity->GetComponent<Animator>())
            {
                animator->ApplyBindPose();
            }
        }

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
