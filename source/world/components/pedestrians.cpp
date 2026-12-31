/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../../profiling/profiler.h"
#include "pedestrians.h"
#include "../roads/road_race.h"
#include "navigation.h"
#include "../../navigation/navigation_world.h"
#include "../traffic/road_traffic_world.h"
#include "animator.h"
#include "camera.h"
#include "ragdoll.h"
#include "render.h"
#include "../../core/engine.h"
#include "../../core/thread_pool.h"
#include "../../core/timer.h"
#include "../../geometry/mesh.h"
#include "../../math/quaternion.h"
#include "../../physics/physics_world.h"
#include "../../resource/resource_cache.h"
#include "../entity.h"
#include "../world.h"
#include "../../../third_party/pugixml/pugixml.hpp"

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        constexpr float sensor_height = 1.0f;
        constexpr float sensor_radius = 0.35f;
        constexpr float look_ahead = 1.8f;
        constexpr float ground_ray_up = 1.5f;
        constexpr float ground_ray_down = 4.0f;
        constexpr float turn_speed = 8.0f;
        constexpr float spawn_clearance = 1.2f;

        constexpr float walker_cell_size = 2.0f; // larger than the 1.5 m queue sensor
        uint64_t walker_cell_key(int32_t x, int32_t z)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(z);
        }
        uint64_t walker_cell_key(const Vector3& position)
        {
            return walker_cell_key(static_cast<int32_t>(floorf(position.x / walker_cell_size)),
                static_cast<int32_t>(floorf(position.z / walker_cell_size)));
        }

        Vector3 planar_normalize(Vector3 value)
        {
            value.y = 0.0f;
            if (value.LengthSquared() > 0.0001f)
            {
                value.Normalize();
            }
            else
            {
                value = Vector3(0.0f, 0.0f, -1.0f);
            }
            return value;
        }
    }

    Pedestrians::Pedestrians(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_bounds_min, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_bounds_max, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_model_file, string);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_count, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_follow_roads, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_building_radius, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_use_navigation, SetUseNavigation, bool);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetNavigationEntityId, SetNavigationEntityId, uint64_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_max_animated, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_animation_radius, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_walk_speed, float);
    }

    Pedestrians::~Pedestrians()
    {
        ReleaseNavigation();
        // never RemoveEntity here, World::Shutdown/RemoveEntity may already hold entity_access_mutex
        CancelPreload();
        for (Walker& walker : m_walkers)
        {
            if (walker.animator)
            {
                walker.animator->Stop();
            }
            if (walker.entity)
            {
                vector<Entity*> nodes;
                nodes.push_back(walker.entity);
                walker.entity->GetDescendants(&nodes);
                for (Entity* node : nodes)
                {
                    if (Render* render = node ? node->GetComponent<Render>() : nullptr)
                    {
                        if (render->GetMesh() == walker.mesh.get())
                        {
                            render->ClearMesh();
                        }
                    }
                }
            }
            walker.entity = nullptr;
            walker.animator = nullptr;
            walker.ragdoll = nullptr;
            walker.mesh.reset();
            walker.dead = false;
        }
        m_walkers.clear();
        m_crowd_geometry.reset();
        m_source_mesh.reset();
    }

    bool Pedestrians::PrepareWorld()
    {
        if (m_preload_state && !m_preload_state->completed.load(std::memory_order_acquire)) return false;
        // Bake the shared walking poses and upload them with world geometry.
        // Only placement depends on the live camera and navigation state.
        if (FinishPreloadOnMainThread() && !m_crowd_geometry)
            m_crowd_geometry = m_source_mesh->CreateCrowdGeometry();
        if (m_follow_roads)
        {
            m_road_network = road_traffic::BuildWorldNetwork(true, m_building_radius);
            m_road_network_revision = Spline::GetRoadNetworkRevision();
        }
        return true;
    }

    void Pedestrians::Start()
    {
        ReleaseNavigation();
        // drop live walkers only, keep a world-load mesh preload so play does not hitch
        for (Walker& walker : m_walkers)
        {
            if (walker.animator)
            {
                walker.animator->Stop();
            }
            if (walker.entity)
            {
                World::RemoveEntity(walker.entity);
            }
            walker.entity = nullptr;
            walker.animator = nullptr;
            walker.ragdoll = nullptr;
            walker.mesh.reset();
            walker.dead = false;
        }
        m_walkers.clear();
        m_next_spawn_index = 0;
        m_lod_timer = 0.0f;
        m_physics_ready = false;
        if (m_follow_roads && (m_road_network.edges.empty() || m_road_network_revision != Spline::GetRoadNetworkRevision()))
        {
            m_road_network = road_traffic::BuildWorldNetwork(true, m_building_radius);
            m_road_network_revision = Spline::GetRoadNetworkRevision();
        }
        BeginSpawn();
    }

    void Pedestrians::CancelPreload()
    {
        if (!m_preload_state)
        {
            return;
        }

        // never spin wait on the main thread, the shared state keeps the worker safe until it finishes
        m_preload_state->cancelled.store(true, memory_order_release);
        m_preload_state.reset();
    }

    void Pedestrians::Stop()
    {
        ReleaseNavigation();
        CancelPreload();

        for (Walker& walker : m_walkers)
        {
            if (walker.animator)
            {
                // This instance is about to release its geometry. Restoring
                // it on the GPU would upload one discarded pose per walker.
                walker.entity->SetActive(false);
                walker.animator->SetSkinInactiveBindPose(false);
                walker.animator->Stop();
            }
            if (walker.entity)
            {
                // drop raw mesh pointers before releasing the shared instance
                // World::Tick also stops every walker later in its entity snapshot.
                // Remove pose consumers while the mesh is alive so that second pass
                // cannot use Animator's cached mesh after walker.mesh is released.
                walker.entity->RemoveComponent<Ragdoll>();
                walker.entity->RemoveComponent<Animator>();
                vector<Entity*> nodes;
                nodes.push_back(walker.entity);
                walker.entity->GetDescendants(&nodes);
                for (Entity* node : nodes)
                {
                    if (Render* render = node ? node->GetComponent<Render>() : nullptr)
                    {
                        if (render->GetMesh() == walker.mesh.get())
                        {
                            render->ClearMesh();
                        }
                    }
                }

                // deferred, world is still iterating Entity::Stop on the live entity list
                World::RemoveEntity(walker.entity);
            }
            walker.entity = nullptr;
            walker.animator = nullptr;
            walker.ragdoll = nullptr;
            walker.mesh.reset();
            walker.dead = false;
        }
        m_walkers.clear();
        // The hidden template and immutable walk poses belong to the world.
        // Only the walker instances and their own skinning buffers are per play.
        m_next_spawn_index = 0;
        m_lod_timer = 0.0f;
        m_physics_ready = false;
    }

    void Pedestrians::Tick()
    {
        SP_PROFILE_CPU();
        // finish editor preload so the mannequin template is hidden under this manager
        if (!m_spawn_ready)
        {
            FinishPreloadOnMainThread();
        }

        if (!Engine::IsPlayingUnpaused())
        {
            return;
        }

        ResolveNavigation();
        // An explicitly configured provider may be disabled, removed or still starting.
        // Wait for it instead of silently resuming spline movement.
        if (m_use_navigation && !m_navigation) return;
        UpdatePopulation(static_cast<float>(Timer::GetDeltaTimeSec()));
        SpawnNext();
        if (m_walkers.empty())
        {
            return;
        }

        const float delta_time = clamp(static_cast<float>(Timer::GetDeltaTimeSec()), 0.0f, 0.1f);
        m_lod_timer += delta_time;
        if (m_lod_timer >= 0.15f)
        {
            m_lod_timer = 0.0f;
            UpdateAnimationLod();
        }

        for (auto cell = m_walker_cells.begin(); cell != m_walker_cells.end();)
        {
            if (cell->second.empty())
                cell = m_walker_cells.erase(cell);
            else
            {
                cell->second.clear();
                ++cell;
            }
        }
        if (m_follow_roads)
        {
            for (Walker& walker : m_walkers)
                if (walker.entity)
                    m_walker_cells[walker_cell_key(walker.entity->GetPosition())].push_back(&walker);
        }

        for (Walker& walker : m_walkers)
        {
            if (!walker.entity)
            {
                continue;
            }

            if (walker.ragdoll && walker.ragdoll->IsDead())
            {
                if (m_navigation) m_navigation->GetMesh().RemoveAgent(walker.navigation_agent);
                walker.navigation_agent = -1;
                walker.dead = true;
                walker.animating = false;
                continue;
            }

            if (walker.dead)
            {
                continue;
            }

            // near animated walkers get path casts, far ones just glide
            if (m_navigation)
            {
                UpdateNavigationWalker(walker, delta_time);
            }
            else if (m_follow_roads)
            {
                const uint64_t old_cell = walker_cell_key(walker.entity->GetPosition());
                UpdateRoadWalker(walker, delta_time);
                const uint64_t new_cell = walker_cell_key(walker.entity->GetPosition());
                if (old_cell != new_cell)
                {
                    auto& previous = m_walker_cells[old_cell];
                    previous.erase(remove(previous.begin(), previous.end(), &walker), previous.end());
                    m_walker_cells[new_cell].push_back(&walker);
                }
            }
            else if (walker.animating)
            {
                UpdateWalker(walker, delta_time);
            }
            else
            {
                UpdateWalkerFar(walker, delta_time);
            }
        }
    }

    void Pedestrians::BeginPreload()
    {
        if (m_count == 0 || m_model_file.empty())
        {
            return;
        }

        // already warming or ready from world load
        if (m_preload_state && !m_preload_state->cancelled.load(memory_order_acquire))
        {
            return;
        }
        if (m_spawn_ready && m_source_mesh)
        {
            return;
        }

        uint32_t flags = Mesh::GetDefaultFlags();
        flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale);
        flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);

        // sync claim if the mesh is already cached so it never sits as a top-level orphan
        if (shared_ptr<Mesh> existing = ResourceCache::GetByPath<Mesh>(m_model_file))
        {
            if (existing->GetRootEntity() && existing->GetSkeleton() && existing->GetAnimationClipCount() > 0)
            {
                m_source_mesh = existing;
                AdoptTemplateRoot();
                return;
            }
        }

        m_preload_state = std::make_shared<PreloadState>();
        const shared_ptr<PreloadState> state = m_preload_state;
        const string model_file = m_model_file;
        ThreadPool::AddTask([state, model_file, flags]()
        {
            World::EntityBatch entity_batch;
            bool succeeded = false;
            if (!state->cancelled.load(memory_order_acquire))
            {
                const shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(model_file, flags);
                succeeded = mesh
                    && mesh->GetRootEntity()
                    && mesh->GetSkeleton()
                    && mesh->GetAnimationClipCount() > 0;
                // hide immediately so the hierarchy never shows a free-floating mannequin
                if (mesh && mesh->GetRootEntity())
                {
                    mesh->GetRootEntity()->SetTransient(true);
                    mesh->GetRootEntity()->SetActive(false);
                }
            }
            entity_batch.Commit();
            state->succeeded.store(succeeded, memory_order_release);
            state->completed.store(true, memory_order_release);
        });
    }

    void Pedestrians::BeginSpawn()
    {
        // A model change in the editor must replace both the template and poses.
        if (m_source_mesh && (ResourceCache::GetByPath<Mesh>(m_model_file) != m_source_mesh || !m_source_mesh->GetRootEntity()))
        {
            m_crowd_geometry.reset();
            m_source_mesh.reset();
            m_spawn_ready = false;
        }
        m_random_state = 0x6d2b79f5;
        m_next_spawn_index = 0;
        m_physics_ready = false;
        m_population.Clear();m_population_timer=10.0f;m_recycle_timer=0.0f;
        m_walkers.reserve(m_count);

        if (m_count == 0 || m_model_file.empty())
        {
            return;
        }

        // keep a finished preload, only kick work if the mesh is not ready yet
        if (!m_spawn_ready || !m_source_mesh)
        {
            m_spawn_ready = false;
            BeginPreload();
        }
    }

    bool Pedestrians::FinishPreloadOnMainThread()
    {
        if (m_spawn_ready && m_source_mesh)
        {
            return true;
        }

        if (!m_preload_state || !m_preload_state->completed.load(memory_order_acquire))
        {
            return false;
        }

        if (!m_preload_state->succeeded.load(memory_order_acquire))
        {
            SP_LOG_ERROR("Pedestrians failed to load model: %s", m_model_file.c_str());
            if (shared_ptr<Mesh> failed = ResourceCache::GetByPath<Mesh>(m_model_file))
            {
                if (Entity* root = failed->GetRootEntity())
                {
                    root->SetTransient(true);
                    root->SetActive(false);
                }
            }
            m_preload_state.reset();
            return false;
        }

        uint32_t flags = Mesh::GetDefaultFlags();
        flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale);
        flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);

        // cache hit from the worker load, root setup stays on the main thread
        m_source_mesh = ResourceCache::Load<Mesh>(m_model_file, flags);
        m_preload_state.reset();
        if (!m_source_mesh || !m_source_mesh->GetRootEntity())
        {
            SP_LOG_ERROR("Pedestrians failed to load model: %s", m_model_file.c_str());
            return false;
        }
        if (!m_source_mesh->GetSkeleton() || m_source_mesh->GetAnimationClipCount() == 0)
        {
            SP_LOG_ERROR("Pedestrians model has no skeleton/clips: %s", m_model_file.c_str());
            Entity* root = m_source_mesh->GetRootEntity();
            root->SetTransient(true);
            root->SetActive(false);
            m_crowd_geometry.reset();
            m_source_mesh.reset();
            return false;
        }

        AdoptTemplateRoot();
        return true;
    }

    void Pedestrians::AdoptTemplateRoot()
    {
        if (!m_source_mesh)
        {
            return;
        }

        Entity* template_root = m_source_mesh->GetRootEntity();
        if (!template_root)
        {
            return;
        }

        template_root->SetTransient(true);
        template_root->SetActive(false);
        template_root->SetParent(GetEntity());
        m_spawn_ready = true;
    }

    void Pedestrians::SpawnNext()
    {
        if (m_next_spawn_index >= m_count)
        {
            return;
        }

        if (!FinishPreloadOnMainThread())
        {
            return;
        }

        // wait until static geometry answers a probe, play-start can outrun physics
        if (m_follow_roads && m_road_network.edges.empty()) return;
        if (!m_follow_roads && !m_physics_ready)
        {
            Vector3 probe;
            const Vector3 city_center(
                (m_bounds_min.x + m_bounds_max.x) * 0.5f,
                m_bounds_max.y,
                (m_bounds_min.z + m_bounds_max.z) * 0.5f
            );
            if (!SampleGround(city_center, probe))
            {
                return;
            }
            m_physics_ready = true;
            SP_LOG_INFO("Pedestrians physics ready, spawning %u walkers", m_count);
        }

        // one walker per tick, crowd fills in after play is already interactive
        constexpr uint32_t max_spawns_per_tick = 1;
        uint32_t spawned = 0;
        while (m_next_spawn_index < m_count && spawned < max_spawns_per_tick)
        {
            if (!SpawnWalker(m_next_spawn_index))
            {
                break;
            }
            m_next_spawn_index++;
            spawned++;
        }
    }

    bool Pedestrians::SpawnWalker(uint32_t index)
    {
        SP_PROFILE_CPU();
        if (!m_source_mesh || !m_source_mesh->GetRootEntity())
        {
            return false;
        }

        Vector3 position;
        Vector3 heading;
        Walker walker;
        if (m_follow_roads)
        {
            if (!FindRoadSpawn(index, walker, position, heading)) return false;
        }
        else if (!FindSpawnPosition(index, position, heading)) return false;

        // No spline fallback while a tile is loading: only spawn on confirmed walkable ground.
        if (m_navigation && !m_navigation->Project(position)) return false;

        // skeleton joints are dropped, a walker only needs its root and the skinned mesh nodes,
        // for the mannequiny that is 2 entities instead of 48
        Entity* template_root = m_source_mesh->GetRootEntity();
        Entity* entity = template_root->CloneVisualOnly();
        if (!entity)
        {
            return false;
        }

        if (!m_crowd_geometry) m_crowd_geometry = m_source_mesh->CreateCrowdGeometry();
        shared_ptr<Mesh> instance_mesh = m_crowd_geometry->CreateSkinnedInstance();
        if (!instance_mesh)
        {
            World::RemoveEntityImmediate(entity);
            return false;
        }

        instance_mesh->SetRootEntity(entity);

        vector<Entity*> nodes;
        nodes.push_back(entity);
        entity->GetDescendants(&nodes);
        for (Entity* node : nodes)
        {
            if (!node)
            {
                continue;
            }

            Render* render = node->GetComponent<Render>();
            if (!render || render->GetMesh() != m_source_mesh.get())
            {
                continue;
            }

            render->SetMesh(instance_mesh.get(), render->GetSubMeshIndex());
            render->SetFlag(RenderFlags::ExcludeFromRayTracing, true);
        }

        entity->SetObjectName("pedestrian_" + to_string(index + 1));
        entity->SetTransient(true);
        entity->SetActive(true);
        entity->SetScale(Vector3::One);
        entity->SetPosition(position);
        entity->SetRotation(Quaternion::FromLookRotation(
            Vector3(-heading.x, 0.0f, -heading.z),
            Vector3::Up
        ));

        Animator* animator = entity->AddComponent<Animator>();
        if (!animator)
        {
            World::RemoveEntityImmediate(entity);
            return false;
        }

        animator->SetBoneEntitiesEnabled(false);
        animator->SetSpeed(0.9f + NextFloat() * 0.3f);
        animator->SetBlendDuration(0.15f);
        animator->SetFootIkEnabled(false);
        animator->SetLoop(true);
        animator->Play("walk");

        Ragdoll* ragdoll = entity->AddComponent<Ragdoll>();
        if (!ragdoll)
        {
            World::RemoveEntityImmediate(entity);
            return false;
        }

        walker.entity = entity;
        walker.animator = animator;
        walker.ragdoll = ragdoll;
        walker.mesh = instance_mesh;
        walker.heading = heading;
        walker.speed = m_walk_speed * (0.85f + NextFloat() * 0.3f);
        walker.ground_y = position.y;
        walker.height_offset = animator->GetFootIkGroundOffset();
        walker.turn_timer = 2.0f + NextFloat() * 6.0f;
        walker.animating = true;
        walker.dead = false;
        if (m_navigation)
        {
            walker.navigation_agent = m_navigation->GetMesh().AddAgent({position.x, position.y, position.z}, walker.speed);
            if (walker.navigation_agent < 0)
            {
                World::RemoveEntityImmediate(entity);
                return false;
            }
        }
        m_walkers.push_back(move(walker));
        return true;
    }

    bool Pedestrians::FindRoadSpawn(uint32_t index, Walker& walker, Vector3& position, Vector3& heading)
    {
        Camera* camera=World::GetCamera();
        if (!camera) return false;
        const Vector3 focus=camera->GetEntity()->GetPosition();
        for (uint32_t attempt=0;attempt<96;++attempt)
        {
            size_t edge;float progress;
            if (!m_population.Sample(m_random_state,edge,progress)) return false;
            const auto pose=m_road_network.edges[edge].lane.Sample(progress);
            if (road_race::Reserves(pose.position)) continue;
            const float distance=(pose.position-focus).Length();
            if (distance<25 || distance>240) continue;
            if (distance<140 && camera->IsInViewFrustum(BoundingBox(pose.position-Vector3(1,0,1),pose.position+Vector3(1,2,1)))) continue;
            bool clear=true;
            for (const Walker& other:m_walkers)
                if (other.entity && other.entity!=walker.entity && (other.entity->GetPosition()-pose.position).LengthSquared()<9) {clear=false;break;}
            if (!clear) continue;
            walker.road_edge=edge;walker.road_path=m_road_network.edges[edge].lane;
            walker.road_progress=progress;walker.route_random=m_random_state | 1u;
            position=pose.position;heading=planar_normalize(pose.tangent);
            if (m_navigation && !m_navigation->Project(position)) continue;
            return true;
        }
        return false;
    }

    void Pedestrians::UpdatePopulation(float delta_time)
    {
        if (!m_follow_roads) return;
        Camera* camera=World::GetCamera();
        if (!camera) return;
        const Vector3 focus=camera->GetEntity()->GetPosition();
        m_population_timer+=delta_time;m_recycle_timer+=delta_time;
        if (m_population_timer>=1.0f)
        {
            m_population.Build(m_road_network,focus,camera->GetEntity()->GetForward(),240);
            m_population_timer=0;
        }
        if (m_recycle_timer<.1f) return;
        m_recycle_timer=0;
        bool recycled = false;
        for (Walker& walker:m_walkers)
        {
            if (!walker.entity) continue;
            const Vector3 old=walker.entity->GetPosition();
            const float distance=(old-focus).Length();
            const bool reserved = road_race::Reserves(old);
            if (!reserved && (recycled || distance<330 || (distance<650 && camera->IsInViewFrustum(BoundingBox(old-Vector3(1),old+Vector3(1,2,1)))))) continue;
            Vector3 position,heading;
            if (!FindRoadSpawn(m_random_state,walker,position,heading))
            {
                road_traffic::Pose pose;
                if (!reserved || !road_traffic::RelocateOutsideRace(m_road_network, focus, m_random_state, walker, pose))
                    continue;
                position = pose.position;
                heading = planar_normalize(pose.tangent);
            }
            if (m_navigation)
            {
                m_navigation->GetMesh().RemoveAgent(walker.navigation_agent);
                walker.navigation_agent = m_navigation->GetMesh().AddAgent({position.x, position.y, position.z}, walker.speed);
                walker.navigation_timer = 0.0f;
                walker.navigation_moving = false;
            }
            if (walker.ragdoll) {walker.ragdoll->SetHitBodyEnabled(false);walker.ragdoll->Stop();}
            walker.dead=false;walker.heading=heading;walker.ground_y=position.y;
            walker.entity->SetPositionAndRotation(position+Vector3::Up*walker.height_offset,
                Quaternion::FromLookRotation(-heading,Vector3::Up));
            if (walker.animator) walker.animator->Pause();
            walker.animating=false;walker.blocked_timer=0;
            if (!reserved) recycled = true;
        }
    }

    void Pedestrians::ReleaseNavigation()
    {
        for (Walker& walker : m_walkers)
        {
            if (m_navigation) m_navigation->GetMesh().RemoveAgent(walker.navigation_agent);
            walker.navigation_agent = -1;
            walker.navigation_moving = false;
            walker.navigation_timer = 0.0f;
        }
        m_navigation.reset();
    }

    void Pedestrians::ResolveNavigation()
    {
        std::shared_ptr<NavigationWorld> next;
        if (m_use_navigation)
        {
            if (m_navigation_entity_id != 0)
            {
                Entity* entity = World::GetEntityById(m_navigation_entity_id);
                if (Navigation* provider = entity ? entity->GetComponent<Navigation>() : nullptr)
                    next = provider->GetWorld();
            }
            else
            {
                for (Entity* entity : World::GetEntities())
                {
                    if (Navigation* provider = entity->GetComponent<Navigation>())
                    {
                        next = provider->GetWorld();
                        if (next) break;
                    }
                }
            }
        }
        if (next == m_navigation) return;
        ReleaseNavigation();
        m_navigation = std::move(next);
        // Never keep crowd slot indices across a rebuild or provider replacement.
        for (Walker& walker : m_walkers)
        {
            if (!walker.dead && walker.animator) walker.animator->Pause();
            walker.animating = false;
        }
    }

    void Pedestrians::UpdateNavigationWalker(Walker& walker, float delta_time)
    {
        auto& mesh = m_navigation->GetMesh();
        navigation::Point position, velocity;
        if (!mesh.GetAgent(walker.navigation_agent, position, velocity))
        {
            // The camera can teleport and evict this agent's tile before recycling catches up.
            mesh.RemoveAgent(walker.navigation_agent);
            walker.navigation_agent = -1;
            walker.navigation_moving = false;
            if (walker.animator) walker.animator->Pause();
            walker.animating = false;
            Vector3 ground = walker.entity->GetPosition() - Vector3::Up * walker.height_offset;
            if (m_navigation->Project(ground))
                walker.navigation_agent = mesh.AddAgent({ground.x, ground.y, ground.z}, walker.speed);
            return;
        }
        const Vector3 movement(velocity[0], 0, velocity[2]);
        walker.navigation_moving = movement.LengthSquared() > 0.01f;
        walker.navigation_timer -= delta_time;
        if (walker.navigation_timer <= 0.0f)
        {
            // Waiting at a destination or blocked: pick a reachable point, never a straight-line teleport.
            if (!walker.navigation_moving || walker.blocked_timer > 20.0f)
            {
                mesh.Wander(walker.navigation_agent, 45.0f);
                walker.blocked_timer = 0.0f;
            }
            walker.navigation_timer = 1.0f + NextFloat();
        }
        walker.blocked_timer += delta_time;
        if (walker.navigation_moving) walker.heading = planar_normalize(movement);
        walker.ground_y = position[1];
        walker.entity->SetPositionAndRotation(Vector3(position[0], position[1] + walker.height_offset, position[2]),
            Quaternion::Lerp(walker.entity->GetRotation(), Quaternion::FromLookRotation(-walker.heading, Vector3::Up),
                std::min(1.0f, delta_time * turn_speed)));
        if (!walker.navigation_moving && walker.animating && walker.animator)
        {
            walker.animator->Pause();
            walker.animating = false;
        }
        if (walker.animator && walker.navigation_moving)
            walker.animator->SetSpeed(movement.Length() / std::max(0.1f, m_walk_speed));
    }

    void Pedestrians::UpdateRoadWalker(Walker& walker, float delta_time)
    {
        auto& path = walker.road_path;
        if (walker.road_edge >= m_road_network.edges.size() || path.points.size() < 2) return;
        for (uint32_t i = 0; i < 4 && path.Length() - walker.road_progress < 12.0f; ++i)
        {
            const size_t next = m_road_network.ChooseExit(walker.road_edge, walker.route_random);
            if (next == road_traffic::invalid) break;
            m_road_network.AppendExit(path, walker.road_edge, next);
            walker.road_edge = next;
        }
        // The authored road supplies height even when distant collision is unloaded.
        // Both animation LODs use the same path, so approaching the crowd never reroutes it.
        float speed=walker.speed;
        if (walker.animating)
        {
            const auto ahead=path.Sample(walker.road_progress+look_ahead);
            if (!IsPathClear(walker.entity->GetPosition(),ahead.position-walker.entity->GetPosition(),look_ahead)) speed=0;
            const Vector3 position = walker.entity->GetPosition();
            const int32_t cell_x = static_cast<int32_t>(floorf(position.x / walker_cell_size));
            const int32_t cell_z = static_cast<int32_t>(floorf(position.z / walker_cell_size));
            for (int32_t z = cell_z - 1; z <= cell_z + 1 && speed > 0.0f; ++z)
            for (int32_t x = cell_x - 1; x <= cell_x + 1 && speed > 0.0f; ++x)
            {
                const auto cell = m_walker_cells.find(walker_cell_key(x, z));
                if (cell == m_walker_cells.end()) continue;
                for (const Walker* other : cell->second)
                {
                    if (other == &walker) continue;
                    const Vector3 offset = other->entity->GetPosition() - position;
                    // Keep the same queue rule, considering only nearby cells.
                    if (Vector3::Dot(other->heading, walker.heading) > .5f &&
                        offset.LengthSquared() < 2.25f && Vector3::Dot(offset, walker.heading) > .2f)
                    {
                        speed = 0.0f;
                        break;
                    }
                }
            }
        }
        walker.road_progress = std::min(path.Length(), walker.road_progress + speed * delta_time);
        path.DiscardBehind(walker.road_progress);
        const auto pose = path.Sample(walker.road_progress);
        walker.heading = planar_normalize(pose.tangent);
        walker.ground_y = pose.position.y;
        walker.entity->SetPositionAndRotation(pose.position + Vector3::Up * walker.height_offset,
            Quaternion::Lerp(walker.entity->GetRotation(),
            Quaternion::FromLookRotation(-walker.heading, Vector3::Up), std::min(1.0f, delta_time * turn_speed)));
    }

    bool Pedestrians::FindSpawnPosition(uint32_t index, Vector3& position, Vector3& heading)
    {
        const float city_x = 934.5f;
        const float city_z = -313.9f;
        const float road_step = 120.0f;

        // deterministic slot on the city road grid, always succeeds
        const bool east_west = (index % 2) == 0;
        const int road = static_cast<int>((index / 2) % 9);
        const float along = -400.0f + static_cast<float>((index * 47) % 801);

        float x = city_x;
        float z = city_z;
        if (east_west)
        {
            x = city_x + along;
            z = city_z + (-480.0f + static_cast<float>(road) * road_step);
            heading = planar_normalize(Vector3((index % 4) < 2 ? 1.0f : -1.0f, 0.0f, 0.0f));
        }
        else
        {
            x = city_x + (-480.0f + static_cast<float>(road) * road_step);
            z = city_z + along;
            heading = planar_normalize(Vector3(0.0f, 0.0f, (index % 4) < 2 ? 1.0f : -1.0f));
        }

        Vector3 ground;
        if (!SampleGround(Vector3(x, m_bounds_max.y, z), ground))
        {
            ground = Vector3(x, 0.0f, z);
        }

        if (!IsPathClear(ground, heading, spawn_clearance))
        {
            heading = planar_normalize(Vector3(-heading.x, 0.0f, -heading.z));
        }

        position = ground;
        return true;
    }

    bool Pedestrians::SampleGround(const Vector3& position, Vector3& ground_position) const
    {
        const float height = std::max(position.y, m_bounds_max.y) + 10.0f;
        const Vector3 origin(position.x, height, position.z);
        const float distance = height - m_bounds_min.y + 10.0f;
        if (!PhysicsWorld::RaycastStatic(origin, Vector3::Down, distance, ground_position))
        {
            return false;
        }

        return true;
    }

    bool Pedestrians::IsPathClear(
        const Vector3& position,
        const Vector3& direction,
        float distance
    ) const
    {
        const Vector3 dir = planar_normalize(direction);
        if (distance <= 0.001f)
        {
            return true;
        }

        Vector3 hit_position;
        float hit_distance = 0.0f;
        Entity* hit_entity = nullptr;
        if (PhysicsWorld::SphereCast(
            position + Vector3::Up * sensor_height,
            dir,
            sensor_radius,
            distance,
            0,
            hit_position,
            hit_distance,
            hit_entity))
        {
            return false;
        }

        return true;
    }

    bool Pedestrians::IsInsideBounds(const Vector3& position, float margin) const
    {
        return position.x >= m_bounds_min.x + margin &&
               position.x <= m_bounds_max.x - margin &&
               position.z >= m_bounds_min.z + margin &&
               position.z <= m_bounds_max.z - margin;
    }

    void Pedestrians::UpdateWalker(Walker& walker, float delta_time)
    {
        Entity* entity = walker.entity;
        Vector3 position = entity->GetPosition();

        walker.turn_timer -= delta_time;
        if (walker.turn_timer <= 0.0f)
        {
            const float yaw = (NextFloat() - 0.5f) * 1.2f;
            const float cos_y = cosf(yaw);
            const float sin_y = sinf(yaw);
            walker.heading = planar_normalize(Vector3(
                walker.heading.x * cos_y - walker.heading.z * sin_y,
                0.0f,
                walker.heading.x * sin_y + walker.heading.z * cos_y
            ));
            walker.turn_timer = 3.0f + NextFloat() * 7.0f;
        }

        if (!IsInsideBounds(position, 4.0f))
        {
            const Vector3 center = (m_bounds_min + m_bounds_max) * 0.5f;
            walker.heading = planar_normalize(Vector3(center.x - position.x, 0.0f, center.z - position.z));
            walker.turn_timer = 2.0f + NextFloat() * 2.0f;
        }

        bool blocked = !IsPathClear(position, walker.heading, look_ahead);
        if (blocked)
        {
            walker.blocked_timer += delta_time;

            // try left then right, fall back to random
            const Vector3 left(-walker.heading.z, 0.0f, walker.heading.x);
            const Vector3 right(walker.heading.z, 0.0f, -walker.heading.x);
            if (IsPathClear(position, left, look_ahead))
            {
                walker.heading = left;
            }
            else if (IsPathClear(position, right, look_ahead))
            {
                walker.heading = right;
            }
            else
            {
                const float yaw = 1.2f + NextFloat() * 2.0f;
                const float sign = (NextUInt() & 1u) ? 1.0f : -1.0f;
                const float cos_y = cosf(yaw * sign);
                const float sin_y = sinf(yaw * sign);
                walker.heading = planar_normalize(Vector3(
                    walker.heading.x * cos_y - walker.heading.z * sin_y,
                    0.0f,
                    walker.heading.x * sin_y + walker.heading.z * cos_y
                ));
            }
            walker.turn_timer = 1.0f + NextFloat() * 2.0f;
        }
        else
        {
            walker.blocked_timer = 0.0f;
        }

        // only step forward when the short path is free
        if (IsPathClear(position, walker.heading, std::max(look_ahead * 0.45f, 0.6f)))
        {
            position.x += walker.heading.x * walker.speed * delta_time;
            position.z += walker.heading.z * walker.speed * delta_time;
        }

        Vector3 ground;
        if (SampleGround(position, ground))
        {
            walker.ground_y = ground.y;
        }
        position.y = walker.ground_y + walker.height_offset;

        const Quaternion target_rot = Quaternion::FromLookRotation(
            Vector3(-walker.heading.x, 0.0f, -walker.heading.z),
            Vector3::Up
        );
        const float t = 1.0f - expf(-turn_speed * delta_time);
        entity->SetPositionAndRotation(position, Quaternion::Lerp(entity->GetRotation(), target_rot, t));
    }

    void Pedestrians::UpdateWalkerFar(Walker& walker, float delta_time)
    {
        Entity* entity = walker.entity;
        Vector3 position = entity->GetPosition();

        walker.turn_timer -= delta_time;
        if (walker.turn_timer <= 0.0f)
        {
            const float yaw = (NextFloat() - 0.5f) * 0.8f;
            const float cos_y = cosf(yaw);
            const float sin_y = sinf(yaw);
            walker.heading = planar_normalize(Vector3(
                walker.heading.x * cos_y - walker.heading.z * sin_y,
                0.0f,
                walker.heading.x * sin_y + walker.heading.z * cos_y
            ));
            walker.turn_timer = 4.0f + NextFloat() * 8.0f;
        }

        if (!IsInsideBounds(position, 4.0f))
        {
            const Vector3 center = (m_bounds_min + m_bounds_max) * 0.5f;
            walker.heading = planar_normalize(Vector3(center.x - position.x, 0.0f, center.z - position.z));
            walker.turn_timer = 2.0f + NextFloat() * 2.0f;
        }

        position.x += walker.heading.x * walker.speed * delta_time;
        position.z += walker.heading.z * walker.speed * delta_time;

        // ground less often, stagger by object id so they do not all raycast one frame
        walker.ground_sample_timer -= delta_time;
        if (walker.ground_sample_timer <= 0.0f)
        {
            walker.ground_sample_timer = 0.35f + static_cast<float>(entity->GetObjectId() % 17u) * 0.02f;
            Vector3 ground;
            if (SampleGround(position, ground))
            {
                walker.ground_y = ground.y;
            }
        }
        position.y = walker.ground_y + walker.height_offset;

        const Quaternion target_rot = Quaternion::FromLookRotation(
            Vector3(-walker.heading.x, 0.0f, -walker.heading.z),
            Vector3::Up
        );
        const float t = 1.0f - expf(-turn_speed * delta_time);
        entity->SetPositionAndRotation(position, Quaternion::Lerp(entity->GetRotation(), target_rot, t));
    }

    void Pedestrians::UpdateAnimationLod()
    {
        Camera* camera = World::GetCamera();
        if (!camera || !camera->GetEntity())
        {
            for (Walker& walker : m_walkers)
            {
                if (walker.dead)
                {
                    continue;
                }

                if (walker.animator && !walker.animating && (!m_navigation || walker.navigation_moving))
                {
                    walker.animator->Resume();
                    walker.animating = true;
                }
                if (walker.ragdoll)
                {
                    walker.ragdoll->SetHitBodyEnabled(true);
                }
            }
            return;
        }

        const Vector3 camera_pos = camera->GetEntity()->GetPosition();
        vector<pair<float, Walker*>> candidates;
        candidates.reserve(m_walkers.size());

        for (Walker& walker : m_walkers)
        {
            if (!walker.entity || !walker.animator || walker.dead)
            {
                continue;
            }

            Vector3 offset = walker.entity->GetPosition() - camera_pos;
            offset.y = 0.0f;
            const float distance_squared = offset.LengthSquared();
            if (walker.ragdoll)
            {
                const float radius=walker.ragdoll->IsHitBodyEnabled() ? 75.0f : 55.0f;
                walker.ragdoll->SetHitBodyEnabled(distance_squared<=radius*radius);
            }
            const float animation_radius=m_animation_radius+(walker.animating ? 20.0f : 0.0f);
            if (distance_squared <= animation_radius * animation_radius && (!m_navigation || walker.navigation_moving))
            {
                candidates.emplace_back(distance_squared, &walker);
            }
            else
            {
                if (walker.animating)
                {
                    walker.animator->Pause();
                    walker.animating = false;
                }
            }
        }

        sort(
            candidates.begin(),
            candidates.end(),
            [](const auto& a, const auto& b)
            {
                return a.first < b.first;
            }
        );

        if (candidates.size() > m_max_animated)
        {
            for (size_t i = m_max_animated; i < candidates.size(); ++i)
            {
                Walker* walker = candidates[i].second;
                if (walker->animating)
                {
                    walker->animator->Pause();
                    walker->animating = false;
                }
            }
            candidates.resize(m_max_animated);
        }

        for (auto& candidate : candidates)
        {
            Walker* walker = candidate.second;
            if (!walker->animating)
            {
                walker->animator->Resume();
                walker->animating = true;
            }
        }
    }

    float Pedestrians::NextFloat()
    {
        return static_cast<float>(NextUInt() & 0x00ffffffu) / static_cast<float>(0x01000000u);
    }

    uint32_t Pedestrians::NextUInt()
    {
        uint32_t state = m_random_state;
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        m_random_state = state;
        return state;
    }

    void Pedestrians::Save(pugi::xml_node& node)
    {
        node.append_attribute("follow_roads") = m_follow_roads;
        if (m_building_radius > 0.0f) node.append_attribute("building_radius") = m_building_radius;
        node.append_attribute("use_navigation") = m_use_navigation;
        node.append_attribute("navigation_entity_id") = m_navigation_entity_id;
        node.append_attribute("count") = m_count;
        node.append_attribute("model_file") = m_model_file.c_str();
        node.append_attribute("bounds_min_x") = m_bounds_min.x;
        node.append_attribute("bounds_min_y") = m_bounds_min.y;
        node.append_attribute("bounds_min_z") = m_bounds_min.z;
        node.append_attribute("bounds_max_x") = m_bounds_max.x;
        node.append_attribute("bounds_max_y") = m_bounds_max.y;
        node.append_attribute("bounds_max_z") = m_bounds_max.z;
        node.append_attribute("max_animated") = m_max_animated;
        node.append_attribute("animation_radius") = m_animation_radius;
        node.append_attribute("walk_speed") = m_walk_speed;
    }

    void Pedestrians::Load(pugi::xml_node& node)
    {
        m_follow_roads = node.attribute("follow_roads").as_bool(false);
        m_building_radius = node.attribute("building_radius").as_float(0.0f);
        m_use_navigation = node.attribute("use_navigation").as_bool(false);
        m_navigation_entity_id = node.attribute("navigation_entity_id").as_ullong(0);
        m_count = node.attribute("count").as_uint(m_count);
        m_model_file = node.attribute("model_file").as_string(m_model_file.c_str());
        m_bounds_min.x = node.attribute("bounds_min_x").as_float(m_bounds_min.x);
        m_bounds_min.y = node.attribute("bounds_min_y").as_float(m_bounds_min.y);
        m_bounds_min.z = node.attribute("bounds_min_z").as_float(m_bounds_min.z);
        m_bounds_max.x = node.attribute("bounds_max_x").as_float(m_bounds_max.x);
        m_bounds_max.y = node.attribute("bounds_max_y").as_float(m_bounds_max.y);
        m_bounds_max.z = node.attribute("bounds_max_z").as_float(m_bounds_max.z);
        m_max_animated = clamp(node.attribute("max_animated").as_uint(m_max_animated), 1u, 128u);
        m_animation_radius = clamp(node.attribute("animation_radius").as_float(m_animation_radius), 20.0f, 500.0f);
        m_walk_speed = clamp(node.attribute("walk_speed").as_float(m_walk_speed), 0.5f, 8.0f);
        m_count = min(m_count, 256u);

        // warm the mannequin on a worker while the editor is still open
        BeginPreload();
        FinishPreloadOnMainThread();
    }
}
