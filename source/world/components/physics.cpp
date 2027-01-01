
/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include "../../profiling/world_work.h"
#include "spline.h"
#include <unordered_map>
#include <unordered_set>
#include "physics.h"
#include "../../commands/console/console_commands.h"
#include "../../profiling/profiler.h"
#include "render.h"
#include "camera.h"
#include "terrain.h"
#include "../entity.h"
#include "../../rhi/vertex.h"
#include "../../physics/physics_world.h"
#ifdef DEBUG
    #define _DEBUG 1
    #undef NDEBUG
#else
    #define NDEBUG 1
    #undef _DEBUG
#endif
#define PX_PHYSX_STATIC_LIB
#include <physx/PxPhysicsAPI.h>
#include "../environment/weather.h"
#include "../environment/ocean_wake.h"
#include "../../geometry/mesh.h"
#include "../../geometry/generated_cache.h"
#include "../../geometry/geometry_processing.h"
#include "../../rendering/renderer.h"
#include "../../rendering/materials/material.h"
#include "../../rendering/resources/geometry_buffer.h"
#include "../../core/progress_tracker.h"
#include "../../core/thread_pool.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
using namespace physx;
//============================

#include "../../physics/physics_conversions.h"
using namespace spartan::physics_detail;

namespace spartan
{
    namespace
    {
        TConsoleVar<bool> cvar_validate_streaming("physics.validate_streaming", false, "Compare spatial collision streaming to a full actor scan");
        constexpr float distance_deactivate = Physics::deactivation_distance;
        constexpr float distance_activate   = Physics::activation_distance;

        // 1.8m total height for an average adult, a capsule totals cylinder_height + 2 * radius
        const float controller_radius   = 0.25f;
        const float standing_height     = 1.3f;  // cylinder height (total = 1.3 + 0.5 = 1.8m)
        const float crouch_height       = 0.5f;  // cylinder height when crouching (total = 0.5 + 0.5 = 1.0m)

        // derivatives
        const float distance_deactivate_squared = distance_deactivate * distance_deactivate;
        const float distance_activate_squared   = distance_activate * distance_activate;

        PxControllerManager* controller_manager = nullptr;

        bool outside_collision_prepare_range(Entity* entity, bool remember = false)
        {
            Camera* camera = World::GetCamera();
            Render* render = entity->GetComponent<Render>();
            if (!camera || !render)
            {
                return false;
            }
            const Vector3 position = camera->GetEntity()->GetPosition();
            const float distance_squared = Vector3::DistanceSquared(position, render->GetBoundingBox().GetClosestPoint(position));
            const uint64_t interest_revision = PhysicsWorld::GetCollisionInterestRevision();
            const bool outside = distance_squared > distance_deactivate_squared && !PhysicsWorld::IsCollisionRelevant(render->GetBoundingBox(), distance_deactivate - distance_activate);
            if (outside && remember && std::isfinite(distance_squared))
            {
                const float distance = sqrtf(distance_squared);
                // Distance to a fixed box is 1-Lipschitz: the camera cannot reach
                // the preparation boundary before moving this far. Round inward.
                const float margin = max(0.01f, distance * 0.00001f);
                entity->SleepPhysicsPreTick(position, max(0.0f, distance - distance_deactivate - margin), interest_revision);
            }
            return outside;
        }

        // fft water buoyancy, applied once per fixed physics step to every submerged dynamic body
        namespace buoyancy
        {
            const float water_density   = 1025.0f; // kg per cubic meter, seawater
            const float max_accel       = 34.0f;   // cap so featherweight bodies don't rocket out of the water
            const float drag_lin_horiz  = 0.85f;   // linear viscous horizontal damping (s^-1) at full submersion
            const float drag_quad_horiz = 0.14f;   // quadratic horizontal form drag factor (m^-1)
            const float drag_lin_vert   = 3.2f;    // linear vertical damping so dropped/shot objects plunge and bob realistically
            const float drag_quad_vert  = 0.28f;   // quadratic vertical plunge/slam drag factor (m^-1)
            const float drag_angular    = 3.2f;    // rotational water damping per second at full submersion
            vector<Physics*> bodies;               // guarded by the physx mutex
            vector<Physics*> floating_bodies;      // created dynamic bodies eligible for buoyancy
        }

        // every live cloth, stepped together inside the fixed physics steps, guarded by the physx mutex
        namespace cloth_registry
        {
            vector<Physics*> cloths;
            vector<Physics*> controllers; // character controllers, cloth can carry them
        }

        // TickController carries a controller on whatever it stands on, the sdk riding only follows the contact point
        // and never turns the rider, so it is switched off to not add the motion twice
        namespace controller_ride
        {
            struct behavior_callback : PxControllerBehaviorCallback
            {
                PxControllerBehaviorFlags getBehaviorFlags(const PxShape&, const PxActor&) override
                {
                    return PxControllerBehaviorFlag::eCCT_USER_DEFINED_RIDE;
                }

                PxControllerBehaviorFlags getBehaviorFlags(const PxController&) override
                {
                    return PxControllerBehaviorFlags(0);
                }

                PxControllerBehaviorFlags getBehaviorFlags(const PxObstacle&) override
                {
                    return PxControllerBehaviorFlags(0);
                }
            };
            behavior_callback behavior;
        }

        // a kinematic body is moved once per frame but simulated in several fixed steps, so its frame motion is
        // spread over those steps, a single jump would leave it with zero velocity in the others and anything
        // that reads its velocity (tires on a turntable or a lift) would see it stand still
        namespace kinematic
        {
            struct motion
            {
                const Physics* owner = nullptr;
                PxRigidDynamic* actor = nullptr;
                PxTransform from;
                PxTransform to;
            };
            vector<motion> motions; // guarded by the physx mutex

            void forget(const Physics* owner)
            {
                motions.erase(remove_if(motions.begin(), motions.end(), [owner](const motion& entry)
                {
                    return entry.owner == owner;
                }), motions.end());
            }

            void queue(const Physics* owner, PxRigidDynamic* actor, const PxTransform& target)
            {
                for (motion& entry : motions)
                {
                    if (entry.actor == actor)
                    {
                        // frames without a step keep the start of the motion and extend it
                        entry.to = target;
                        return;
                    }
                }
                motions.push_back({ owner, actor, actor->getGlobalPose(), target });
            }
        }

    }

    Physics::Physics(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_is_static, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_is_kinematic, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_mass, SetMass, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_friction, SetFriction, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_friction_rolling, SetFrictionRolling, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_restitution, SetRestitution, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_position_lock, SetPositionLock, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_rotation_lock, SetRotationLock, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_center_of_mass, SetCenterOfMass, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_velocity, Vector3);
        // runtime physx handles must not be copied through generic component attributes
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_body_type, SetBodyType, BodyType);

        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        buoyancy::bodies.push_back(this);
    }

    // Per scattered entity. Leaves reference the original actor indices, so sorting the
    // index never changes instance ownership. Rebuild after geometry or actor edits.
    struct Physics::ActivationIndex
    {
        struct Entry { Vector3 position; uint32_t actor; };
        struct Node
        {
            BoundingBox bounds;
            uint32_t first, count, active;
            uint32_t left = 0, right = 0;
        };
        vector<Entry> entries;
        vector<Node> nodes;
        uint32_t actor_count = 0;

        uint32_t BuildNode(uint32_t first, uint32_t count, const vector<bool>& active)
        {
            Vector3 lo = entries[first].position, hi = lo;
            for (uint32_t i = first + 1; i < first + count; ++i)
            {
                lo = Vector3::Min(lo, entries[i].position);
                hi = Vector3::Max(hi, entries[i].position);
            }
            const auto index = static_cast<uint32_t>(nodes.size());
            nodes.push_back({BoundingBox(lo, hi), first, count, 0});
            if (count > 12)
            {
                const Vector3 span = hi - lo;
                const int axis = span.x >= span.y && span.x >= span.z ? 0 : span.y > span.z ? 1 : 2;
                auto coordinate = [axis](const Vector3& p) { return axis == 0 ? p.x : axis == 1 ? p.y : p.z; };
                // One partition suffices for uniformly scattered vegetation.
                // Fall back to a median split for outliers or coincident points.
                const float midpoint = coordinate(lo) + coordinate(span) * 0.5f;
                auto begin = entries.begin() + first;
                const auto split = partition(begin, begin + count, [&](const Entry& entry) { return coordinate(entry.position) < midpoint; });
                uint32_t left = static_cast<uint32_t>(split - begin);
                if (left < count / 4 || count - left < count / 4)
                {
                    left = count / 2;
                    nth_element(begin, begin + left, begin + count,
                        [&](const Entry& a, const Entry& b) { return coordinate(a.position) < coordinate(b.position); });
                }
                nodes[index].left = BuildNode(first, left, active);
                nodes[index].right = BuildNode(first + left, count - left, active);
                nodes[index].active = nodes[nodes[index].left].active + nodes[nodes[index].right].active;
            }
            else
            {
                for (uint32_t i = first; i < first + count; ++i)
                    nodes[index].active += active[entries[i].actor];
            }
            return index;
        }

        template<typename TestActor>
        void Visit(uint32_t index, const Vector3& camera, TestActor& test_actor)
        {
            Node& node = nodes[index];
            CountWorldWork(WorldWork::physics_activation_cells_tested);
            const bool may_wake = node.active < node.count &&
                (Vector3::DistanceSquared(camera, node.bounds.GetClosestPoint(camera)) <= distance_activate_squared ||
                 PhysicsWorld::IsCollisionRelevant(node.bounds));
            const bool may_sleep = node.active && !may_wake &&
                Vector3::Max((camera - node.bounds.GetMin()).Abs(), (camera - node.bounds.GetMax()).Abs()).LengthSquared() > distance_deactivate_squared &&
                !PhysicsWorld::IsCollisionAreaCovered(node.bounds, distance_deactivate - distance_activate);
            if (!may_wake && !may_sleep)
            {
                CountWorldWork(WorldWork::physics_activation_cells_skipped);
                return;
            }
            if (node.left)
            {
                Visit(node.left, camera, test_actor);
                Visit(node.right, camera, test_actor);
                node.active = nodes[node.left].active + nodes[node.right].active;
            }
            else
            {
                node.active = 0;
                for (uint32_t i = node.first; i < node.first + node.count; ++i)
                    node.active += test_actor(entries[i].actor, entries[i].position);
            }
        }
    };

    Physics::~Physics()
    {
        {
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            buoyancy::bodies.erase(remove(buoyancy::bodies.begin(), buoyancy::bodies.end(), this), buoyancy::bodies.end());
        }

        if (m_precooked_convex_mesh)
        {
            ReleaseCookedConvexMesh(m_precooked_convex_mesh);
            m_precooked_convex_mesh = nullptr;
        }
        if (m_precooked_mesh)
        {
            if (m_precooked_mesh_is_convex)
            {
                static_cast<PxConvexMesh*>(m_precooked_mesh)->release();
            }
            else
            {
                static_cast<PxTriangleMesh*>(m_precooked_mesh)->release();
            }
            m_precooked_mesh = nullptr;
        }

        Remove();
    }

    void Physics::Initialize()
    {
        Component::Initialize();
    }

    BodyType Physics::DetectBodyType()
    {
        Render* render = GetEntity()->GetComponent<Render>();
        if (render)
        {
            // check if the mesh is a simple primitive shape (case-insensitive)
            string mesh_name = render->GetMeshName();
            transform(mesh_name.begin(), mesh_name.end(), mesh_name.begin(), ::tolower);

            if (mesh_name.find("cube") != string::npos || mesh_name.find("box") != string::npos)
            {
                return BodyType::Box;
            }
            else if (mesh_name.find("sphere") != string::npos)
            {
                return BodyType::Sphere;
            }
            else if (mesh_name.find("capsule") != string::npos || mesh_name.find("cylinder") != string::npos)
            {
                return BodyType::Capsule;
            }
            else if (mesh_name.find("plane") != string::npos || mesh_name.find("quad") != string::npos)
            {
                return BodyType::Plane;
            }
            else
            {
                // default to mesh collision for complex shapes
                return BodyType::Mesh;
            }
        }

        // no render - default to box (common for invisible colliders/triggers)
        return BodyType::Box;
    }

    void Physics::Shutdown()
    {
        // release the controller manager (created lazily when first controller is made)
        if (controller_manager)
        {
            controller_manager->release();
            controller_manager = nullptr;
        }
    }

    void Physics::Remove()
    {
        m_activation_valid = false;
        m_activation_index.reset();
        // serialize physx writes, async scene loading runs this on worker threads in parallel
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());

        PhysicsWorld::UnregisterStepCallback(this);
        kinematic::forget(this);
        buoyancy::floating_bodies.erase(remove(buoyancy::floating_bodies.begin(), buoyancy::floating_bodies.end(), this), buoyancy::floating_bodies.end());
        if (m_custom_body)
        {
            m_custom_body->Remove();
            if (m_has_custom_actor) m_actors.clear(); // custom body already released its actors
            m_has_custom_actor = false;
        }

        // release controller if it exists
        // skip if controller_manager was already released during shutdown
        if (m_controller && controller_manager)
        {
            static_cast<PxController*>(m_controller)->release();
            m_controller = nullptr;
        }
        {
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            cloth_registry::controllers.erase(remove(cloth_registry::controllers.begin(), cloth_registry::controllers.end(), this), cloth_registry::controllers.end());
        }

        // release all actors
        // skip if physics world was already shut down (scene is null)
        if (Entity* entity = GetEntity())
        {
            const uint64_t entity_id = entity->GetObjectId();
            OceanWake::UnregisterObstacle(entity_id);
            OceanWake::Displace(entity_id, nullptr, 0);
            for (auto* body : m_actors)
            {
                if (body)
                {
                    OceanWake::Displace(entity_id ^ (reinterpret_cast<uintptr_t>(body) * 0x9e3779b97f4a7c15ull), nullptr, 0);
                }
            }
        }
        for (auto* body : m_actors)
        {
            if (body && PhysicsWorld::GetScene())
            {
                PxRigidActor* actor = static_cast<PxRigidActor*>(body);
                PhysicsWorld::RemoveActor(actor);
                actor->release();
            }
        }
        m_actors.clear();
        m_static_instance_positions.clear();
        m_buoyancy_samples.clear();
        m_buoyancy_in_water.clear();
        m_controller_in_water = false;
        m_actors_active.clear();

        // release material (shared by both controller and regular bodies)
        // skip if physics world was already shut down
        if (m_material && PhysicsWorld::GetPhysics())
        {
            static_cast<PxMaterial*>(m_material)->release();
            m_material = nullptr;
        }

        // Release the component's cooked-mesh reference after its actors/shapes.
        // Remember the actual type: body settings may already have changed before Remove().
        if (m_mesh)
        {
            if (PhysicsWorld::GetPhysics())
            {
                if (m_mesh_is_heightfield)
                    static_cast<PxHeightField*>(m_mesh)->release();
                else if (m_mesh_is_convex)
                    static_cast<PxConvexMesh*>(m_mesh)->release();
                else
                    static_cast<PxTriangleMesh*>(m_mesh)->release();
            }
            m_mesh                 = nullptr;
            m_mesh_is_heightfield  = false;
            m_mesh_is_convex       = false;
        }

        // release cloth state
        if (!m_cloth_particles.empty())
        {
            if (Render* render = GetEntity()->GetComponent<Render>())
            {
                render->ClearBoundingBoxOverride();
            }
        }
        m_cloth_particles.clear();
        m_cloth_constraints.clear();
        m_cloth_bend_constraints.clear();
        m_cloth_tethers.clear();
        m_cloth_particle_tether.clear();
        m_cloth_canonical_triangles.clear();
        m_cloth_indices.clear();
        m_cloth_base_vertices.clear();
        m_cloth_weld_map.clear();
        m_cloth_vertex_count         = 0;
        m_cloth_canonical_count      = 0;
        m_cloth_global_vertex_offset = 0;
        m_cloth_released             = false;
        m_cloth_stepped              = false;
        m_cloth_grab_index           = UINT32_MAX;
        cloth_registry::cloths.erase(remove(cloth_registry::cloths.begin(), cloth_registry::cloths.end(), this), cloth_registry::cloths.end());
        if (cloth_registry::cloths.empty())
        {
            PhysicsWorld::UnregisterStepCallback(&cloth_registry::cloths);
        }
    }

    void Physics::OnInstancesChanged()
    {
        if (StreamsCollision()) World::NotifyCollisionChanged(GetEntity());
        m_instances_dirty = true;
        GetEntity()->RefreshPreTickGate();
    }

    void Physics::ReactivateActor(size_t index)
    {
        if (!m_actors[index])
        {
            // A distant static copy only owns an index entry until first use.
            Render* render = GetEntity()->GetComponent<Render>();
            if (!m_static_instance_positions.empty() && render && index < render->GetInstanceCount())
                CreateBodyRange(static_cast<uint32_t>(index), static_cast<uint32_t>(index + 1), false);
            return;
        }
        auto* actor = static_cast<PxRigidActor*>(m_actors[index]);
        if (!m_static_instance_positions.empty())
        {
            // PhysX only shifts actors in the scene. Restore the detached copy
            // from its world position once, even after many origin changes.
            PxTransform pose = actor->getGlobalPose();
            pose.p = to_px_vec3(PhysicsWorld::ToPhysicsPosition(m_static_instance_positions[index]));
            actor->setGlobalPose(pose);
        }
        PhysicsWorld::AddActor(actor);
        m_actors_active[index] = true;
        ++m_actors_active_count;
    }

    void Physics::SetInstanceSuppressed(uint32_t index, bool suppressed)
    {
        if (index >= m_instances_suppressed.size())
        {
            if (!suppressed)
                return;
            m_instances_suppressed.resize(index + 1, false);
        }
        if (m_instances_suppressed[index] == suppressed)
            return;
        m_instances_suppressed[index] = suppressed;

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        if (suppressed && index < m_actors.size() && index < m_actors_active.size() && m_actors[index] && m_actors_active[index])
        {
            PhysicsWorld::RemoveActor(static_cast<PxRigidActor*>(m_actors[index]));
            m_actors_active[index] = false;
            m_actors_active_count--;
        }
        else if (!suppressed && !m_distance_streaming && index < m_actors.size() && index < m_actors_active.size() && !m_actors_active[index])
        {
            ReactivateActor(index);
        }
        if (StreamsCollision()) World::NotifyCollisionChanged(GetEntity());
        // distance activation adds a streamed actor back once it is in range
        m_activation_valid = false;
    }

    bool Physics::PrepareWorld()
    {
        // Consume prewarmed meshes before gameplay. CreateBodies keeps distant
        // static actors out of the scene until collision streaming needs them.
        if (!m_needs_creation || (!m_precooked_mesh && m_is_static && StreamsGeometry() &&
            m_distance_streaming && outside_collision_prepare_range(GetEntity()))) return true;
        m_needs_creation = false;
        Create();
        return true;
    }

    bool Physics::NeedsStreamingRetry() const
    {
        return m_needs_activation_retry || (m_needs_creation && (!StreamsGeometry() || !outside_collision_prepare_range(GetEntity())));
    }

    void Physics::PreTick()
    {
        CountWorldWork(WorldWork::physics_pretick_calls);
        // physx treats a main thread write during worker actor creation as concurrent access and corrupts its pruner tree
        if (ProgressTracker::IsLoading())
        {
            return;
        }

        // Static actors do not synchronize transforms from PhysX in play mode.
        // Creation and instance edits still run immediately when requested.
        if (m_is_static && !m_needs_creation && !m_instances_dirty &&
            Engine::IsFlagSet(EngineMode::Playing) && m_body_type != BodyType::Controller &&
            m_body_type != BodyType::Custom && m_body_type != BodyType::Cloth)
        {
            CountWorldWork(WorldWork::physics_static_clean_skips);
            return;
        }

        // deferred creation after loading (render component needs to be available first)
        if (m_needs_creation)
        {
            // Match static collision streaming before cooking, not only after
            // allocating actors for the entire island. Prepare at the outer
            // radius so collision is ready before the 40 m activation boundary.
            if (m_is_static && StreamsGeometry() && m_distance_streaming && outside_collision_prepare_range(GetEntity(), true))
            {
                CountWorldWork(WorldWork::physics_creation_far_skips);
                return;
            }
            // Spread static mesh cooking across frames so driving into a new
            // town/junction never stalls the main thread. Anything within immediate
            // activation or collision-interest range still cooks immediately.
            static double creation_tick_ms = -1.0;
            static float creation_time_ms = 0.0f;
            const double tick_ms = Timer::GetTimeMs();
            if (creation_tick_ms != tick_ms)
            {
                creation_tick_ms = tick_ms;
                creation_time_ms = 0.0f;
            }
            const bool is_playing = Engine::IsFlagSet(EngineMode::Playing);
            bool allow_defer = !is_playing;
            if (is_playing && m_is_static && StreamsGeometry() && m_distance_streaming && creation_time_ms >= 1.5f)
            {
                Camera* camera = World::GetCamera();
                Render* render = GetEntity()->GetComponent<Render>();
                if (camera && render)
                {
                    const Vector3 cam_pos = camera->GetEntity()->GetPosition();
                    const BoundingBox& bounds = render->GetBoundingBox();
                    const float immediate_radius = 18.0f;
                    const float dist_sq = Vector3::DistanceSquared(cam_pos, bounds.GetClosestPoint(cam_pos));
                    allow_defer = dist_sq > immediate_radius * immediate_radius;
                }
            }
            if (allow_defer && creation_time_ms >= (is_playing ? 1.5f : 2.0f))
            {
                return;
            }

            // The bake is read on a worker. Only a body that is about to be touched waits for the disk.
            if (m_collision_bake && !m_precooked_mesh)
            {
                PrefetchCollision();
                if (m_collision_bake && !AdoptPrefetchedCollision() && m_collision_bake)
                {
                    bool urgent = false;
                    Camera* camera = World::GetCamera();
                    Render* render = GetEntity()->GetComponent<Render>();
                    if (is_playing && render)
                    {
                        const BoundingBox& bounds = render->GetBoundingBox();
                        urgent = PhysicsWorld::IsCollisionRelevant(bounds, 0.0f);
                        if (camera && !urgent)
                        {
                            const Vector3 position = camera->GetEntity()->GetPosition();
                            urgent = Vector3::DistanceSquared(position, bounds.GetClosestPoint(position)) <= 18.0f * 18.0f;
                        }
                    }
                    if (!urgent)
                    {
                        return;
                    }
                }
            }

            const Stopwatch creation_timer;
            m_needs_creation = false;
            CountWorldWork(WorldWork::physics_created);
            Create();
            creation_time_ms += creation_timer.GetElapsedTimeMs();
        }

        // a live drag rewrites the instance list many times a frame, the actors follow it once here
        if (m_instances_dirty)
        {
            m_instances_dirty = false;
            CountWorldWork(WorldWork::physics_instances_rebuilt);
            RebuildInstanceActors();
        }

        // sync physics transforms to entities before other components (like camera) tick
        // this ensures child entities have up-to-date parent transforms when they compute matrices
        const bool is_playing  = Engine::IsFlagSet(EngineMode::Playing);
        const float delta_time = static_cast<float>(Timer::GetDeltaTimeSec());

        if (!is_playing)
        {
            UpdateShapeGeometry();
        }

        switch (m_body_type)
        {
            case BodyType::Controller:
                CountWorldWork(WorldWork::physics_controller_updates);
                TickController(is_playing, delta_time);
                break;

            case BodyType::Custom:
                if (m_custom_body) m_custom_body->Tick(is_playing);
                break;

            case BodyType::Cloth:
                CountWorldWork(WorldWork::physics_cloth_updates);
                TickCloth(is_playing);
                break;

            default:
                if (!m_is_static)
                {
                    CountWorldWork(WorldWork::physics_dynamic_syncs);
                    TickDynamicBodies(is_playing);
                }
                else if (!is_playing)
                {
                    CountWorldWork(WorldWork::physics_editor_static_syncs);
                    SyncStaticPoses();
                }
                break;
        }
        GetEntity()->RefreshPreTickGate();
    }

    void Physics::Tick()
    {
        // the entity is published before Create finishes appending actors, so reading m_actors here would race
        if (ProgressTracker::IsLoading())
        {
            return;
        }

        // distance-based activation/deactivation for static actors
        if (StreamsCollision())
        {
            TickDistanceActivation();
        }
    }

    void Physics::SetEntityActive(const bool active)
    {
        // controllers, cloth and custom bodies own their scene membership
        if (m_body_type == BodyType::Controller || m_body_type == BodyType::Cloth || m_has_custom_actor)
        {
            return;
        }

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        if (!PhysicsWorld::GetScene())
        {
            return;
        }

        if (m_actors_active.size() != m_actors.size())
        {
            m_actors_active.resize(m_actors.size(), true);
            m_actors_active_count = static_cast<uint32_t>(std::count(m_actors_active.begin(), m_actors_active.end(), true));
        }

        const bool streamed = m_is_static && m_distance_streaming;
        for (size_t i = 0; i < m_actors.size(); i++)
        {
            PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[i]);
            if (!actor)
            {
                continue;
            }

            if (!active && m_actors_active[i])
            {
                PhysicsWorld::RemoveActor(actor);
                m_actors_active[i] = false;
                m_actors_active_count--;
            }
            else if (active && !m_actors_active[i] && !streamed && !IsInstanceSuppressed(static_cast<uint32_t>(i)))
            {
                ReactivateActor(i);
            }
        }
        m_activation_valid = false;
    }

    void Physics::SetCollisionTag(uint32_t tag)
    {
        if (m_collision_tag == tag)
        {
            return;
        }

        m_collision_tag = tag;
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
        for (void* body : m_actors)
        {
            if (PxRigidActor* actor = static_cast<PxRigidActor*>(body))
            {
                tag_actor_shapes(actor, m_collision_tag);
                if (scene && actor->getScene() == scene)
                {
                    scene->resetFiltering(*actor);
                }
            }
        }
    }

    void Physics::SetDistanceStreaming(bool enabled)
    {
        if (m_distance_streaming == enabled)
        {
            return;
        }
        World::InvalidatePhysicsViews(GetEntity(), true);
        m_distance_streaming = enabled;
        if (enabled) World::NotifyCollisionChanged(GetEntity());
        m_activation_valid   = false;

        if (!enabled)
        {
            // bring back every actor the camera streamed out, and create collision that was deferred for being far away
            for (size_t i = 0; i < m_actors.size() && i < m_actors_active.size(); i++)
            {
                if (!m_actors_active[i] && !IsInstanceSuppressed(static_cast<uint32_t>(i)))
                {
                    ReactivateActor(i);
                }
            }
            GetEntity()->WakePhysicsPreTick();
            GetEntity()->RefreshPreTickGate();
        }
    }

    void Physics::TickController(bool is_playing, float delta_time)
    {
        if (!m_controller)
        {
            return;
        }

        // Driving disables the player capsule, but the chase camera remains its
        // child. Gravity/platform motion here would move that camera again after
        // the car positioned it, depending on the entity pre-tick order.
        if (is_playing && !m_enabled)
        {
            m_velocity = Vector3::Zero;
            m_ground_actor = nullptr;
            m_ground_yaw = 0.0f;
            return;
        }

        PxCapsuleController* controller = static_cast<PxCapsuleController*>(m_controller);

        if (is_playing)
        {
            // the editor camera can end up under the terrain, lift the capsule out so it falls onto the surface instead of being trapped
            if (!m_controller_was_playing)
            {
                LiftControllerAboveTerrain();
            }
            m_controller_was_playing = true;

            // a proxy of this capsule already fell through the last frame's physics steps against the cloth, the capsule takes
            // its rise and its velocity as they are, adding the pushes on top of its own gravity would pump every bounce higher
            bool on_cloth    = false;
            float cloth_rise = 0.0f;
            {
                lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
                on_cloth          = m_cloth_proxy_started;
                m_cloth_supported = on_cloth && m_cloth_proxy_push.y > 0.0f;
                if (on_cloth)
                {
                    m_velocity.y = m_cloth_proxy_velocity.y;
                    cloth_rise   = m_cloth_proxy_offset.y;
                }
                m_cloth_proxy_started = false;
                m_cloth_proxy_push    = Vector3::Zero;
            }

            // apply gravity
            if (!on_cloth)
            {
                m_velocity.y += PhysicsWorld::GetGravity().y * delta_time;
            }

            // buoyancy and interactive wading/swimming fluid coupling
            {
                PxExtendedVec3 position      = controller->getPosition();
                const Vector3 world_position = PhysicsWorld::ToWorldPosition(Vector3(static_cast<float>(position.x), static_cast<float>(position.y), static_cast<float>(position.z)));
                float water_height           = 0.0f;
                float water_depth            = 0.0f;
                if (Renderer::GetWaterHeight(world_position, water_height, &water_depth))
                {
                    // body wading or swimming through the sea parts the water smoothly using real velocity and torso radius
                    const float radius = controller->getRadius();
                    const float shaft  = controller->getHeight();
                    const float height = shaft + 2.0f * radius;
                    const float feet   = world_position.y - 0.5f * height;
                    const float wading = clamp(water_height - feet, 0.0f, height);
                    // in a shallow basin the feet make the waves, see OceanWake::DisplaceFoot
                    if (wading > 0.0f && water_depth > OceanWake::wade_depth)
                    {
                        // integrate the two spherical caps and the straight section at the current waterline
                        const auto cap = [radius](float h) { return math::pi * h * h * (radius - h / 3.0f); };
                        const float volume    = cap(min(wading, radius)) + math::pi * radius * radius * clamp(wading - radius, 0.0f, shaft) + cap(radius) - cap(clamp(height - wading, 0.0f, radius));
                        const float influence = OceanWake::SurfaceInfluence(water_height - feet - height, 2.0f * radius);
                        const float horiz_spd = sqrtf(m_velocity.x * m_velocity.x + m_velocity.z * m_velocity.z);
                        const float swim_aer  = clamp((horiz_spd - 1.2f) / 6.0f, 0.0f, 0.35f);
                        const float body_rad  = max(radius * 1.15f, 0.42f);
                        const OceanWakeColumn column =
                        {
                            world_position.x,
                            world_position.z,
                            volume * influence,
                            body_rad,
                            m_velocity.x,
                            m_velocity.y,
                            m_velocity.z,
                            swim_aer
                        };
                        OceanWake::Displace(GetEntity()->GetObjectId(), &column, 1);
                        m_controller_in_water = true;
                    }
                    else if (m_controller_in_water)
                    {
                        OceanWake::Displace(GetEntity()->GetObjectId(), nullptr, 0);
                        m_controller_in_water = false;
                    }

                    water_height += OceanWake::SampleHeight(world_position.x, world_position.z);

                    const float waterline = 0.28f; // meters above the capsule center the water settles at
                    const float depth     = water_height - (world_position.y + waterline);
                    if (depth > 0.0f)
                    {
                        // buoyant lift keeps the player's eyes clear of calm water while bobbing naturally on swells and wakes
                        const float buoyancy_gain = 30.0f;
                        const float water_drag    = 5.5f + 0.55f * fabsf(m_velocity.y);
                        m_velocity.y += (depth * buoyancy_gain - m_velocity.y * water_drag) * delta_time;

                        // passing boat wakes and wave currents gently push the swimming body
                        const Vector2 wake_vel       = OceanWake::SampleVelocity(world_position.x, world_position.z);
                        const float current_coupling = clamp(delta_time * 1.4f, 0.0f, 0.2f);
                        m_velocity.x += (wake_vel.x - m_velocity.x) * current_coupling * 0.35f;
                        m_velocity.z += (wake_vel.y - m_velocity.z) * current_coupling * 0.35f;
                    }
                }
                else if (m_controller_in_water)
                {
                    OceanWake::Displace(GetEntity()->GetObjectId(), nullptr, 0);
                    m_controller_in_water = false;
                }
            }

            // ride the ground, the feet stay where they were on it so a moving or turning body carries the capsule
            // along its path and the view turns with it, the move still collides so a wall can push the rider off
            PxVec3 ride(0.0f);
            {
                PxRigidActor* ground = static_cast<PxRigidActor*>(GetGroundActor());
                if (ground && ground == m_ground_actor && ground->is<PxRigidDynamic>())
                {
                    const PxTransform previous = to_px_transform(m_ground_position_previous, m_ground_rotation_previous);
                    const PxTransform current  = ground->getGlobalPose();
                    const PxExtendedVec3 foot  = controller->getFootPosition();
                    const PxVec3 feet(static_cast<float>(foot.x), static_cast<float>(foot.y), static_cast<float>(foot.z));
                    ride = current.transform(previous.transformInv(feet)) - feet;

                    // the twist of the turn about the up axis, tilting platforms do not roll the view
                    const PxQuat turn = current.q * previous.q.getConjugate();
                    m_ground_yaw     += 2.0f * atan2f(turn.y, turn.w);
                }

                m_ground_actor = ground;
                if (ground)
                {
                    from_px_transform(ground->getGlobalPose(), m_ground_position_previous, m_ground_rotation_previous);
                }
            }

            // move controller
            PxControllerFilters filters;
            filters.mFilterFlags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC;
            const float rise = on_cloth ? cloth_rise : m_velocity.y * delta_time;
            PxControllerCollisionFlags collision_flags = controller->move(ride + PxVec3(0.0f, rise, 0.0f), 0.001f, delta_time, filters);

            // reset vertical velocity on ground collision
            if (collision_flags & PxControllerCollisionFlag::eCOLLISION_DOWN)
            {
                m_velocity.y = 0.0f;
            }

            // sync physx -> entity position and compute xz velocity
            PxExtendedVec3 pos_ext   = controller->getPosition();
            Vector3 pos_previous     = GetEntity()->GetPosition();
            Vector3 pos              = PhysicsWorld::ToWorldPosition(Vector3(static_cast<float>(pos_ext.x), static_cast<float>(pos_ext.y), static_cast<float>(pos_ext.z)));
            GetEntity()->SetPosition(pos);

            // the velocity is relative to the ground, standing still on a turntable is not walking
            if (delta_time > 0.0f)
            {
                m_velocity.x = (pos.x - pos_previous.x - ride.x) / delta_time;
                m_velocity.z = (pos.z - pos_previous.z - ride.z) / delta_time;
            }
        }
        else
        {
            // editor mode: sync entity -> physx
            Vector3 entity_pos = PhysicsWorld::ToPhysicsPosition(GetEntity()->GetPosition());
            controller->setPosition(PxExtendedVec3(entity_pos.x, entity_pos.y, entity_pos.z));
            m_velocity               = Vector3::Zero;
            m_cloth_supported        = false;
            m_controller_was_playing = false;
            m_ground_actor           = nullptr;
            m_ground_yaw             = 0.0f;
        }
    }

    void Physics::LiftControllerAboveTerrain()
    {
        Terrain* terrain = Terrain::FindActive();
        if (!m_controller || !terrain)
        {
            return;
        }

        PxCapsuleController* controller = static_cast<PxCapsuleController*>(m_controller);
        PxExtendedVec3 position         = controller->getPosition();
        const Vector3 world_position = PhysicsWorld::ToWorldPosition(Vector3(static_cast<float>(position.x), static_cast<float>(position.y), static_cast<float>(position.z)));
        float terrain_height            = 0.0f;
        if (!terrain->SampleHeight(world_position.x, world_position.z, terrain_height))
        {
            return;
        }

        // the controller position is the capsule center, its feet sit half the height plus one radius below it
        const float feet_offset = controller->getHeight() * 0.5f + controller->getRadius();
        const float minimum_y   = terrain_height + feet_offset;
        if (static_cast<float>(position.y) >= minimum_y)
        {
            return;
        }

        // a small lift keeps the capsule from resolving against the surface it just left
        const float clearance = 0.1f;
        const Vector3 lifted  = Vector3(static_cast<float>(position.x), minimum_y + clearance, static_cast<float>(position.z));
        controller->setPosition(PxExtendedVec3(lifted.x, lifted.y, lifted.z));
        GetEntity()->SetPosition(PhysicsWorld::ToWorldPosition(lifted));
        m_velocity = Vector3::Zero;
    }

    void Physics::TickDynamicBodies(bool is_playing)
    {
        // a mesh convex compound can sit on an entity without a render, its meshes live on the children
        Render* render = GetEntity()->GetComponent<Render>();

        for (uint32_t i = 0; i < static_cast<uint32_t>(m_actors.size()); i++)
        {
            if (!m_actors[i])
            {
                continue;
            }

            PxRigidActor* actor     = static_cast<PxRigidActor*>(m_actors[i]);
            PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>();

            // get transform (from instance or entity)
            auto get_transform = [&]() -> math::Matrix
            {
                if (render && render->HasInstancing() && i < render->GetInstanceCount())
                {
                    return render->GetInstance(i, true);
                }
                if (i == 0)
                {
                    return GetEntity()->GetMatrix();
                }
                return math::Matrix(); // invalid - caller should skip
            };

            if (is_playing)
            {
                if (m_is_kinematic && dynamic)
                {
                    // sync entity -> physx (kinematic target, reached over this frame's fixed steps)
                    math::Matrix transform = get_transform();
                    if (transform == math::Matrix())
                    {
                        continue;
                    }
                    lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
                    kinematic::queue(this, dynamic, to_px_transform(transform));
                }
                else
                {
                    // sync physx -> entity (simulated dynamic)
                    if (i == 0)
                    {
                        Vector3 pos;
                        Quaternion rot;
                        from_px_transform(actor->getGlobalPose(), pos, rot);
                        GetEntity()->SetPositionAndRotation(pos, rot);
                        if (dynamic)
                        {
                            const PxVec3 v = dynamic->getLinearVelocity();
                            m_pre_step_velocity = Vector3(v.x, v.y, v.z);
                        }
                    }
                }
            }
            else
            {
                // editor mode: sync entity -> physx
                math::Matrix transform = get_transform();
                if (transform == math::Matrix())
                {
                    continue;
                }

                actor->setGlobalPose(to_px_transform(transform));

                // reset velocities for non-kinematics
                if (dynamic && !m_is_kinematic)
                {
                    dynamic->setLinearVelocity(PxVec3(0, 0, 0));
                    dynamic->setAngularVelocity(PxVec3(0, 0, 0));
                }
            }
        }
    }

    void Physics::TickBuoyancy(float step_dt)
    {
        // Called from the fixed step loop which already holds the PhysX mutex.
        if (buoyancy::floating_bodies.empty() || !Renderer::HasWater())
            return;

        for (Physics* body : buoyancy::floating_bodies)
        {
            body->ApplyBuoyancy(step_dt);
        }
    }

    void Physics::GetDynamicEntities(vector<Entity*>& entities)
    {
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        entities.clear();
        for (Physics* body : buoyancy::floating_bodies)
            if (Entity* entity = body->GetEntity(); entity && entity->GetActive())
                entities.push_back(entity);
    }

    void Physics::TickKinematics(uint32_t step_index, uint32_t step_count)
    {
        // called from the fixed step loop which already holds the physx mutex
        if (step_count == 0)
        {
            return;
        }

        const float t = static_cast<float>(step_index + 1) / static_cast<float>(step_count);
        for (const kinematic::motion& entry : kinematic::motions)
        {
            if (!entry.actor->getScene())
            {
                continue;
            }

            // shortest arc, a quaternion and its negation are the same rotation
            const PxQuat to_rotation = entry.from.q.dot(entry.to.q) < 0.0f ? -entry.to.q : entry.to.q;
            PxQuat rotation          = entry.from.q * (1.0f - t) + to_rotation * t;
            rotation.normalize();
            entry.actor->setKinematicTarget(PxTransform(entry.from.p + (entry.to.p - entry.from.p) * t, rotation));
        }

        if (step_index + 1 == step_count)
        {
            kinematic::motions.clear();
        }
    }

    void Physics::ShiftOrigin(const Vector3& shift)
    {
        // The scene has shifted its actors and joint caches. CCT state, removed
        // actors awaiting streaming activation, and vehicle query caches belong
        // to the engine and must follow once, without moving any entity.
        const PxVec3 delta(shift.x, shift.y, shift.z);
        if (controller_manager) controller_manager->shiftOrigin(delta);
        for (kinematic::motion& entry : kinematic::motions)
        {
            entry.from.p -= delta;
            entry.to.p   -= delta;
        }
        for (Physics* component : buoyancy::bodies)
        {
            // Active static instances have already moved with the scene.
            // Detached ones are restored lazily by ReactivateActor.
            if (!component->m_static_instance_positions.empty())
                continue;

            for (void* entry : component->m_actors)
            {
                auto* actor = static_cast<PxRigidActor*>(entry);
                if (actor && !actor->getScene())
                {
                    PxTransform pose = actor->getGlobalPose();
                    pose.p -= delta;
                    actor->setGlobalPose(pose);
                }
            }
            if (component->m_custom_body) component->m_custom_body->ShiftOrigin(shift);
        }
    }

    // Partition each collider into body-local columns once. Ray lengths distribute its actual
    // volume across the footprint, so forces and wakes follow the collider through a roll.
    vector<Physics::BuoyancySample> Physics::BuildBuoyancySamples(void* entry)
    {
        PxRigidActor* actor = static_cast<PxRigidActor*>(entry);
        vector<PxShape*> shapes(actor->getNbShapes());
        actor->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
        vector<BuoyancySample> samples;
        for (PxShape* shape : shapes)
        {
            const PxGeometry& geometry = shape->getGeometry();
            const PxTransform pose = shape->getLocalPose();
            PxBounds3 bounds;
            if (!shape->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE) || !PxGeometryQuery::computeGeomBounds(bounds, geometry, pose))
                continue;

            const PxMassProperties properties(geometry);
            const float volume = properties.mass; // unit-density mass is volume
            if (!(volume > 0.0f) || !isfinite(volume))
                continue;

            const PxVec3 size  = bounds.getDimensions();
            const size_t first = samples.size();
            float total_length = 0.0f;
            // adaptive hull sampling so boats and rafts follow their true curved footprint while small crates stay compact
            const int slices_x   = clamp(static_cast<int>(ceilf(size.x / 0.55f)), 3, 6);
            const int slices_z   = clamp(static_cast<int>(ceilf(size.z / 0.55f)), 3, 10);
            const float cell_x   = size.x / static_cast<float>(slices_x);
            const float cell_z   = size.z / static_cast<float>(slices_z);
            const float cell_rad = max(0.5f * sqrtf(cell_x * cell_z), 0.24f);
            for (int z = 0; z < slices_z; z++)
            {
                for (int x = 0; x < slices_x; x++)
                {
                    const float cx = bounds.minimum.x + size.x * ((x + 0.5f) / static_cast<float>(slices_x));
                    const float cz = bounds.minimum.z + size.z * ((z + 0.5f) / static_cast<float>(slices_z));
                    const float pad = max(0.001f, size.y * 0.01f);
                    const PxVec3 above(cx, bounds.maximum.y + pad, cz);
                    const PxVec3 below(cx, bounds.minimum.y - pad, cz);
                    const float reach = above.y - below.y;
                    PxGeomRaycastHit top, bottom;
                    if (!PxGeometryQuery::raycast(above, PxVec3(0,-1,0), geometry, pose, reach, PxHitFlag::eDEFAULT, 1, &top) ||
                        !PxGeometryQuery::raycast(below, PxVec3(0,1,0), geometry, pose, reach, PxHitFlag::eDEFAULT, 1, &bottom))
                        continue;

                    const float lo = below.y + bottom.distance;
                    const float hi = above.y - top.distance;
                    if (hi > lo)
                    {
                        samples.push_back({Vector3(cx, (lo + hi) * 0.5f, cz),
                            Vector3(cell_x, hi - lo, cell_z) * 0.5f, hi - lo, cell_rad});
                        total_length += hi - lo;
                    }
                }
            }
            if (total_length > 0.0f)
            {
                // Preserve both the collider volume and its first moment when fully submerged.
                PxVec3 weighted_center(0.0f);
                for (size_t i = first; i < samples.size(); i++)
                    weighted_center += to_px_vec3(samples[i].center) * (samples[i].volume / total_length);
                const Vector3 correction = from_px_vec3(pose.transform(properties.centerOfMass) - weighted_center);
                for (size_t i = first; i < samples.size(); i++)
                {
                    samples[i].center += correction;
                    samples[i].volume *= volume / total_length;
                }
            }
            else
            {
                const float fallback_rad = max(0.5f * sqrtf(size.x * size.z), 0.28f);
                samples.push_back({from_px_vec3(pose.transform(properties.centerOfMass)), from_px_vec3(bounds.getExtents()), volume, fallback_rad});
            }
        }
        return samples;
    }

    void Physics::ApplyBuoyancy(float step_dt)
    {
        if (!m_enabled || m_is_static || m_is_kinematic)
            return;

        const float gravity = -PhysicsWorld::GetGravity().y;
        const float dt      = max(step_dt, 1.0f / 500.0f);
        const Vector3 origin = PhysicsWorld::GetOrigin();
        m_buoyancy_samples.resize(m_actors.size());
        m_buoyancy_in_water.resize(m_actors.size(), false);
        for (size_t index = 0; index < m_actors.size(); index++)
        {
            PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[index]);
            PxRigidDynamic* dynamic = actor ? actor->is<PxRigidDynamic>() : nullptr;
            if (!dynamic || !actor->getScene())
                continue;

            auto& samples = m_buoyancy_samples[index];
            if (samples.empty())
                samples = BuildBuoyancySamples(actor);
            const PxTransform pose = dynamic->getGlobalPose();
            const PxVec3 vertical  = pose.q.rotateInv(PxVec3(0, 1, 0)).abs();
            const PxVec3 size      = dynamic->getWorldBounds().getDimensions();
            const float footprint  = max(size.x, size.z);
            const uint64_t id      = GetEntity()->GetObjectId() ^ (reinterpret_cast<uintptr_t>(actor) * 0x9e3779b97f4a7c15ull);

            float total = 0.0f;
            for (const BuoyancySample& sample : samples)
                total += sample.volume;
            if (total <= 0.0f)
                continue;

            const float mass            = max(dynamic->getMass(), 0.5f);
            const float lift_per_volume = min(buoyancy::water_density * gravity, mass * buoyancy::max_accel / total);
            const PxVec3 body_vel       = dynamic->getLinearVelocity();
            const float body_speed_h    = sqrtf(body_vel.x * body_vel.x + body_vel.z * body_vel.z);
            const float inv_body_spd    = body_speed_h > 0.1f ? 1.0f / body_speed_h : 0.0f;
            const PxVec3 com_world      = pose.transform(dynamic->getCMassLocalPose().p);

            thread_local vector<OceanWakeColumn> wake;
            thread_local vector<PxVec3> sample_points;
            thread_local vector<float> sample_spans;
            thread_local vector<float> sample_depths;
            thread_local vector<float> sample_xz;
            thread_local vector<float> sample_wake_h;
            thread_local vector<Vector2> sample_wake_v;

            const size_t sample_count = samples.size();
            wake.clear();
            wake.reserve(sample_count);
            sample_points.resize(sample_count);
            sample_spans.resize(sample_count);
            sample_depths.resize(sample_count);
            sample_xz.resize(sample_count * 2);
            sample_wake_h.resize(sample_count);
            sample_wake_v.resize(sample_count);

            bool any_wet   = false;
            float immersed = 0.0f;
            Vector2 wake_vel_sum(0.0f, 0.0f);

            for (size_t s_idx = 0; s_idx < sample_count; s_idx++)
            {
                const BuoyancySample& sample = samples[s_idx];
                const PxVec3 point           = pose.transform(to_px_vec3(sample.center));
                const Vector3 world          = from_px_vec3(point) + origin;
                sample_points[s_idx]         = point;
                sample_xz[s_idx * 2 + 0]     = world.x;
                sample_xz[s_idx * 2 + 1]     = world.z;

                float sea = 0.0f;
                if (!Renderer::GetWaterHeight(world, sea))
                {
                    sample_spans[s_idx]  = 0.0f;
                    sample_depths[s_idx] = -1e6f;
                    wake.push_back({world.x, world.z, 0.0f, sample.radius, 0.0f, 0.0f, 0.0f, 0.0f});
                    continue;
                }

                const float span       = max(2.0f * vertical.dot(to_px_vec3(sample.half_extents)), 0.001f);
                const float depth      = sea - world.y + 0.5f * span;
                sample_spans[s_idx]    = span;
                sample_depths[s_idx]   = depth;
                const PxVec3 point_vel = PxRigidBodyExt::getVelocityAtPos(*dynamic, point);
                if (depth > 0.0f)
                {
                    any_wet = true;
                    const float influence = OceanWake::SurfaceInfluence(depth - span, footprint);
                    // centerline stern prop-wash / transom eddy entrains turbulent aerated bubbles
                    float stern_aeration = 0.0f;
                    if (body_speed_h > 2.2f && footprint > 2.0f)
                    {
                        const PxVec3 rel_com  = point - com_world;
                        const float along     = (rel_com.x * body_vel.x + rel_com.z * body_vel.z) * inv_body_spd;
                        const float across    = fabsf(-rel_com.x * body_vel.z + rel_com.z * body_vel.x) * inv_body_spd;
                        const float sternness = clamp((-along - footprint * 0.15f) / max(footprint * 0.30f, 0.4f), 0.0f, 1.0f);
                        const float center    = expf(-(across * across) / max(0.32f, footprint * 0.06f));
                        const float speed_t   = clamp((body_speed_h - 2.2f) / 10.0f, 0.0f, 1.0f);
                        stern_aeration        = sternness * sternness * center * speed_t * influence;
                    }
                    wake.push_back(
                    {
                        world.x,
                        world.z,
                        sample.volume * min(depth / span, 1.0f) * influence,
                        sample.radius,
                        point_vel.x,
                        point_vel.y,
                        point_vel.z,
                        stern_aeration
                    });
                }
                else
                {
                    // keep fixed column indexing per body so pitching/planing never shuffles column correspondence
                    wake.push_back({world.x, world.z, 0.0f, sample.radius, point_vel.x, point_vel.y, point_vel.z, 0.0f});
                }
            }

            // single-lock batched wake height + surface current query across all hull columns
            OceanWake::SampleBatch(sample_xz.data(), sample_wake_h.data(), sample_wake_v.data(), static_cast<uint32_t>(sample_count));

            for (size_t s_idx = 0; s_idx < sample_count; s_idx++)
            {
                const float span = sample_spans[s_idx];
                if (span <= 0.0f)
                {
                    continue;
                }
                const float wet = clamp((sample_depths[s_idx] + sample_wake_h[s_idx]) / span, 0.0f, 1.0f);
                if (wet > 0.0f)
                {
                    const float volume = samples[s_idx].volume * wet;
                    immersed += volume;
                    PxRigidBodyExt::addForceAtPos(*dynamic, PxVec3(0.0f, lift_per_volume * volume, 0.0f), sample_points[s_idx], PxForceMode::eFORCE);

                    const Vector2& wv = sample_wake_v[s_idx];
                    wake_vel_sum.x   += wv.x * volume;
                    wake_vel_sum.y   += wv.y * volume;
                }
            }

            if (any_wet)
            {
                OceanWake::Displace(id, wake.data(), static_cast<uint32_t>(wake.size()));
                m_buoyancy_in_water[index] = true;
            }
            else if (m_buoyancy_in_water[index])
            {
                OceanWake::Displace(id, nullptr, 0);
                m_buoyancy_in_water[index] = false;
            }

            if (immersed <= 0.0f)
                continue;

            // unconditionally stable exponential-form hydrodynamic drag relative to wake surface current
            // works smoothly across every mass (1 kg shot cubes to multi-ton boats) without freezing or reversing velocity
            const float submersion = clamp(immersed / total, 0.0f, 1.0f);
            const Vector2 wake_vel = wake_vel_sum / immersed;
            const PxVec3 rel_vel(body_vel.x - wake_vel.x, body_vel.y, body_vel.z - wake_vel.y);
            const float rel_spd_h  = sqrtf(rel_vel.x * rel_vel.x + rel_vel.z * rel_vel.z);
            const float rel_spd_v  = fabsf(rel_vel.y);

            const float rate_h = (buoyancy::drag_lin_horiz + buoyancy::drag_quad_horiz * min(rel_spd_h, 30.0f)) * submersion;
            const float rate_v = (buoyancy::drag_lin_vert  + buoyancy::drag_quad_vert  * min(rel_spd_v, 30.0f)) * submersion;
            const float eff_h  = (1.0f - expf(-rate_h * dt)) / dt;
            const float eff_v  = (1.0f - expf(-rate_v * dt)) / dt;

            dynamic->addForce(PxVec3(-rel_vel.x * eff_h, -rel_vel.y * eff_v, -rel_vel.z * eff_h), PxForceMode::eACCELERATION);

            const float rate_ang = buoyancy::drag_angular * submersion;
            const float eff_ang  = (1.0f - expf(-rate_ang * dt)) / dt;
            dynamic->addTorque(dynamic->getAngularVelocity() * -eff_ang, PxForceMode::eACCELERATION);
        }
    }

    // editor only, keeps a static body under a hand moved entity
    //
    // the entity matrix is hoisted and tested first, rewriting a pose rewrites the static pruner entry
    // behind it, and a scattered prop owns one actor per copy, so doing that unconditionally every frame
    // costs more than the rest of the scene put together
    void Physics::SyncStaticPoses()
    {
        const Matrix matrix = GetEntity()->GetMatrix();
        if (matrix == m_transform_previous)
        {
            return;
        }
        m_transform_previous = matrix;

        Render* render      = GetEntity()->GetComponent<Render>();
        const bool instanced = render && render->HasInstancing();

        // the instance list can shrink before the actors are rebuilt, never index past it
        uint32_t count = static_cast<uint32_t>(m_actors.size());
        if (instanced)
        {
            count = min(count, render->GetInstanceCount());
        }

        for (uint32_t i = 0; i < count; i++)
        {
            PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[i]);
            if (!actor)
            {
                continue;
            }

            // an instanced render owns one actor per copy, writing the entity matrix into all of them
            // stacks every hull on the entity origin instead of leaving them where they were scattered
            const Matrix transform = instanced ? render->GetInstance(i, true) : matrix;
            if (!m_static_instance_positions.empty())
                m_static_instance_positions[i] = transform.GetTranslation();
            actor->setGlobalPose(to_px_transform(transform));
        }
    }

    void Physics::TickDistanceActivation()
    {
        CountWorldWork(WorldWork::physics_activation_calls);
        if (m_actors.empty()) { CountWorldWork(WorldWork::physics_activation_empty_skips); return; }
        Camera* camera = World::GetCamera();
        Render* render = GetEntity()->GetComponent<Render>();
        if (!camera || !render)
        {
            return;
        }

        const Vector3 camera_pos = camera->GetEntity()->GetPosition();

        // ensure tracking vector matches actor count
        if (m_actors_active.size() != m_actors.size())
        {
            m_actors_active.resize(m_actors.size(), true);
            m_actors_active_count = static_cast<uint32_t>(m_actors.size());
            m_activation_valid = false;
        }

        // a scattered prop entity owns one actor per instance, and a populated world has tens of
        // thousands of them, so walking every instance every frame is the single largest cost in the
        // editor. they all sit inside one world box, and once the set is fully asleep a box that cannot
        // reach the activation radius rejects the whole entity in constant time
        const BoundingBox& bounds = render->GetBoundingBox();
        const float box_distance_squared = Vector3::DistanceSquared(
            camera_pos,
            bounds.GetClosestPoint(camera_pos)
        );

        if (m_actors_active_count == 0 && box_distance_squared > distance_activate_squared && !PhysicsWorld::IsCollisionRelevant(bounds))
        {
            m_needs_activation_retry = false;
            CountWorldWork(WorldWork::physics_activation_box_skips);
            return;
        }

        // A streamed static can be moved by a script or its parent while asleep.
        // Bring its shapes to the current pose before putting them back in the scene.
        if (Engine::IsFlagSet(EngineMode::Playing) && m_body_type != BodyType::Custom)
        {
            UpdateShapeGeometry();
            SyncStaticPoses();
        }

        // the instance list can shrink before the actors are rebuilt, never index past it
        const bool instanced = render->HasInstancing();
        uint32_t count       = static_cast<uint32_t>(m_actors.size());
        if (instanced)
        {
            count = min(count, render->GetInstanceCount());
        }

        // Moving participants often invalidate the camera cache for a whole town.
        // For one active, non-instanced actor the box is the exact sleep test.
        // Leave the old revision stale so a later move still gets a fresh test.
        const uint64_t interest_revision = PhysicsWorld::GetCollisionInterestRevision();
        if (!instanced && count == 1 && m_actors_active[0] && !m_needs_activation_retry &&
            !m_activation_index && m_activation_collision_revision != interest_revision &&
            (box_distance_squared <= distance_deactivate_squared ||
             PhysicsWorld::IsCollisionRelevant(bounds, distance_deactivate - distance_activate)))
        {
            CountWorldWork(WorldWork::physics_activation_box_skips);
            return;
        }

        const Matrix& world = GetEntity()->GetMatrix();
        // Distance to a fixed point (or box) changes by at most the camera's
        // displacement. Until that displacement reaches the closest hysteresis
        // boundary, no actor can change state. Edits invalidate the proof.
        const uint64_t instance_revision = render->GetInstanceRevision();
        const bool same_geometry = m_activation_valid && world == m_activation_world &&
            instance_revision == m_activation_instance_revision && bounds == m_activation_bounds;
        if (same_geometry && !m_needs_activation_retry && m_activation_collision_revision == interest_revision &&
            (camera_pos == m_activation_camera ||
             Vector3::DistanceSquared(camera_pos, m_activation_camera) < m_activation_slack * m_activation_slack))
        {
            CountWorldWork(WorldWork::physics_activation_cached_skips);
            return;
        }
        m_needs_activation_retry = false;
        static double activation_budget_tick_ms = -1.0;
        static uint32_t activation_budget_added = 0;
        const double tick_ms = Timer::GetTimeMs();
        if (activation_budget_tick_ms != tick_ms)
        {
            activation_budget_tick_ms = tick_ms;
            activation_budget_added = 0;
        }
        const bool is_playing = Engine::IsFlagSet(EngineMode::Playing);
        constexpr uint32_t max_distant_activations_per_frame = 48;
        constexpr float urgent_activation_radius_sq = 20.0f * 20.0f;

        float activation_slack = distance_activate;
        auto test_actor = [&](uint32_t i, const Vector3& closest_point) -> bool
        {
            CountWorldWork(WorldWork::physics_actors_tested);
            const float distance_squared = Vector3::DistanceSquared(camera_pos, closest_point);
            const BoundingBox interest_bounds = instanced ? BoundingBox(closest_point, closest_point) : bounds;
            const bool active = m_actors_active[i];
            if (active && distance_squared > distance_deactivate_squared && !PhysicsWorld::IsCollisionRelevant(interest_bounds, distance_deactivate - distance_activate))
            {
                CountWorldWork(WorldWork::physics_actors_deactivated);
                PhysicsWorld::RemoveActor(static_cast<PxRigidActor*>(m_actors[i]));
                m_actors_active[i] = false;
                --m_actors_active_count;
            }
            else if (!active && (distance_squared <= distance_activate_squared || PhysicsWorld::IsCollisionRelevant(interest_bounds)))
            {
                if (is_playing && distance_squared > urgent_activation_radius_sq && activation_budget_added >= max_distant_activations_per_frame)
                {
                    m_needs_activation_retry = true;
                    return false;
                }
                CountWorldWork(WorldWork::physics_actors_activated);
                ReactivateActor(i);
                if (distance_squared > urgent_activation_radius_sq)
                {
                    ++activation_budget_added;
                }
            }
            return m_actors_active[i];
        };

        if (instanced && count >= 32)
        {
            if (!m_activation_index) m_activation_index = make_unique<ActivationIndex>();
            auto& index = *m_activation_index;
            if (!same_geometry || index.actor_count != count)
            {
                index.entries.clear();
                index.nodes.clear();
                index.actor_count = count;
                index.entries.reserve(count);
                index.nodes.reserve(count / 3);
                for (uint32_t i = 0; i < count; ++i)
                    if ((m_actors[i] || !m_static_instance_positions.empty()) && !IsInstanceSuppressed(i))
                        index.entries.push_back({render->GetInstancePosition(i, world), i});
                if (!index.entries.empty())
                    index.BuildNode(0, static_cast<uint32_t>(index.entries.size()), m_actors_active);
            }
            const bool validate = cvar_validate_streaming.GetValue();
            vector<bool> expected;
            if (validate)
            {
                expected.reserve(index.entries.size());
                for (const auto& entry : index.entries)
                {
                    const bool active = m_actors_active[entry.actor];
                    const float extra = active ? distance_deactivate - distance_activate : 0.0f;
                    expected.push_back(Vector3::DistanceSquared(camera_pos, entry.position) <=
                        (active ? distance_deactivate_squared : distance_activate_squared) ||
                        PhysicsWorld::IsCollisionRelevant(BoundingBox(entry.position, entry.position), extra));
                }
            }
            if (!index.nodes.empty()) index.Visit(0, camera_pos, test_actor);
            if (validate)
            {
                CountWorldWork(WorldWork::physics_actors_validated, expected.size());
                for (size_t i = 0; i < expected.size(); ++i)
                    if (expected[i] != m_actors_active[index.entries[i].actor])
                        CountWorldWork(WorldWork::physics_activation_mismatches);
            }
            // Reclassify tree nodes when the viewer moves. Untested leaves cannot
            // contribute to the per-actor displacement certificate below.
            activation_slack = 0.0f;
        }
        else
        {
            m_activation_index.reset();
            for (uint32_t i = 0; i < count; ++i)
            {
                if (!m_actors[i] || IsInstanceSuppressed(i)) continue;
                const Vector3 point = instanced ? render->GetInstancePosition(i, world) : bounds.GetClosestPoint(camera_pos);
                const float threshold = test_actor(i, point) ? distance_deactivate : distance_activate;
                activation_slack = min(activation_slack, fabsf(Vector3::Distance(point, camera_pos) - threshold));
            }
        }
        m_activation_instance_revision = instance_revision;
        m_activation_collision_revision = interest_revision;
        m_activation_camera = camera_pos;
        m_activation_world = world;
        m_activation_bounds = bounds;
        // Round conservatively at the boundary; a false miss only costs a rescan.
        m_activation_slack = max(0.0f, activation_slack - 0.001f);
        // The index tracks actual active counts, including actors deferred by
        // the budget. A retry must visit it again, but the geometry is valid.
        m_activation_valid = true;
    }

    void Physics::Save(pugi::xml_node& node)
    {
        node.append_attribute("mass")             = m_mass;
        node.append_attribute("friction")         = m_friction;
        node.append_attribute("friction_rolling") = m_friction_rolling;
        node.append_attribute("restitution")      = m_restitution;
        node.append_attribute("is_static")        = m_is_static;
        node.append_attribute("is_kinematic")     = m_is_kinematic;
        node.append_attribute("position_lock_x")  = m_position_lock.x;
        node.append_attribute("position_lock_y")  = m_position_lock.y;
        node.append_attribute("position_lock_z")  = m_position_lock.z;
        node.append_attribute("rotation_lock_x")  = m_rotation_lock.x;
        node.append_attribute("rotation_lock_y")  = m_rotation_lock.y;
        node.append_attribute("rotation_lock_z")  = m_rotation_lock.z;
        node.append_attribute("center_of_mass_x") = m_center_of_mass.x;
        node.append_attribute("center_of_mass_y") = m_center_of_mass.y;
        node.append_attribute("center_of_mass_z") = m_center_of_mass.z;
        node.append_attribute("use_convex_hull") = m_use_convex_hull;
        node.append_attribute("distance_streaming") = m_distance_streaming;
        node.append_attribute("body_type")        = static_cast<int>(m_body_type);

        // cloth parameters
        node.append_attribute("cloth_stiffness")      = m_cloth_stiffness;
        node.append_attribute("cloth_damping")         = m_cloth_damping;
        node.append_attribute("cloth_bending")         = m_cloth_bending;
        node.append_attribute("cloth_iterations")      = m_cloth_iterations;
        node.append_attribute("cloth_wind_enabled")    = m_cloth_wind_enabled;
        node.append_attribute("cloth_pin_direction_x") = m_cloth_pin_direction.x;
        node.append_attribute("cloth_pin_direction_y") = m_cloth_pin_direction.y;
        node.append_attribute("cloth_pin_direction_z") = m_cloth_pin_direction.z;
        node.append_attribute("cloth_pin_mode")        = static_cast<uint32_t>(m_cloth_pin_mode);
    }

    void Physics::Load(pugi::xml_node& node)
    {
        PhysicsSettings settings;
        settings.mass             = node.attribute("mass").as_float(0.001f);
        settings.friction         = node.attribute("friction").as_float(1.0f);
        settings.friction_rolling = node.attribute("friction_rolling").as_float(0.002f);
        settings.restitution      = node.attribute("restitution").as_float(0.2f);
        settings.is_static        = node.attribute("is_static").as_bool(true);
        settings.is_kinematic     = node.attribute("is_kinematic").as_bool(false);
        settings.position_lock.x  = node.attribute("position_lock_x").as_float(0.0f);
        settings.position_lock.y  = node.attribute("position_lock_y").as_float(0.0f);
        settings.position_lock.z  = node.attribute("position_lock_z").as_float(0.0f);
        settings.rotation_lock.x  = node.attribute("rotation_lock_x").as_float(0.0f);
        settings.rotation_lock.y  = node.attribute("rotation_lock_y").as_float(0.0f);
        settings.rotation_lock.z  = node.attribute("rotation_lock_z").as_float(0.0f);
        settings.center_of_mass.x = node.attribute("center_of_mass_x").as_float(0.0f);
        settings.center_of_mass.y = node.attribute("center_of_mass_y").as_float(0.0f);
        settings.center_of_mass.z = node.attribute("center_of_mass_z").as_float(0.0f);
        settings.use_convex_hull = node.attribute("use_convex_hull").as_bool(settings.use_convex_hull);
        settings.distance_streaming = node.attribute("distance_streaming").as_bool(settings.distance_streaming);
        settings.body_type        = static_cast<BodyType>(node.attribute("body_type").as_int(static_cast<int>(BodyType::Max)));

        // cloth parameters
        settings.cloth_stiffness    = node.attribute("cloth_stiffness").as_float(0.9f);
        settings.cloth_damping      = node.attribute("cloth_damping").as_float(0.01f);
        settings.cloth_bending      = node.attribute("cloth_bending").as_float(0.3f);
        settings.cloth_iterations   = node.attribute("cloth_iterations").as_uint(8);
        settings.cloth_wind_enabled = node.attribute("cloth_wind_enabled").as_bool(true);
        settings.cloth_pin_direction.x = node.attribute("cloth_pin_direction_x").as_float(0.0f);
        settings.cloth_pin_direction.y = node.attribute("cloth_pin_direction_y").as_float(1.0f);
        settings.cloth_pin_direction.z = node.attribute("cloth_pin_direction_z").as_float(0.0f);
        settings.cloth_pin_mode        = static_cast<ClothPinMode>(node.attribute("cloth_pin_mode").as_uint(0));

        ApplySettings(settings);
    }

    void Physics::SetMass(float mass)
    {
        // approximate mass from volume
        if (mass == mass_from_volume)
        {
            if (m_body_type == BodyType::Max)
            {
                SP_LOG_WARNING("This call will be ignored. You need to set the body type before setting mass from volume.");
                return;
            }

            if (m_body_type == BodyType::Plane)
            {
                mass = 1.0f; // infinite plane, use default mass
            }
            else if (m_body_type == BodyType::Controller)
            {
                mass = 70.0f; // approximate human mass
            }
            else
            {
                constexpr float density = 1000.0f; // kg per cubic meter, water
                float volume            = ComputeVolume();
                if (volume > 0.0f)
                {
                    mass = volume * density;
                }
            }
        }

        // ensure safe physx mass range
        PhysicsSettings settings = GetSettings();
        settings.mass = mass;
        settings.Validate();
        m_mass = settings.mass;

        if (m_body_type == BodyType::Cloth)
        {
            float inverse_mass = static_cast<float>(max(m_cloth_canonical_count, 1u)) / m_mass;
            for (ClothParticle& particle : m_cloth_particles)
            {
                if (particle.inverse_mass > 0.0f)
                {
                    particle.inverse_mass = inverse_mass;
                }
            }
        }

        // update mass for all dynamic bodies
        for (auto* body : m_actors)
        {
            if (body)
            {
                if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
                {
                    // Preserve the mass distribution (including a custom inertia tensor) as mass changes.
                    if (dynamic->getMass() > 0.0f && m_center_of_mass == Vector3::Zero && m_body_type != BodyType::Custom)
                    {
                        dynamic->setMassSpaceInertiaTensor(dynamic->getMassSpaceInertiaTensor() * (m_mass / dynamic->getMass()));
                    }
                    dynamic->setMass(m_mass);
                    // update inertia if center of mass is set
                    if (m_center_of_mass != Vector3::Zero)
                    {
                        PxVec3 p(m_center_of_mass.x, m_center_of_mass.y, m_center_of_mass.z);
                        PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass, &p);
                    }
                }
            }
        }
    }

    void Physics::SetFriction(float friction)
    {
        PhysicsSettings settings = GetSettings();
        settings.friction = friction;
        settings.Validate();
        friction = settings.friction;
        if (m_friction == friction)
        {
            return;
        }

        m_friction = friction;
        if (m_material)
        {
            static_cast<PxMaterial*>(m_material)->setStaticFriction(m_friction);
        }
    }

    void Physics::SetFrictionRolling(float friction_rolling)
    {
        PhysicsSettings settings = GetSettings();
        settings.friction_rolling = friction_rolling;
        settings.Validate();
        friction_rolling = settings.friction_rolling;
        if (m_friction_rolling == friction_rolling)
        {
            return;
        }

        m_friction_rolling = friction_rolling;
        if (m_material)
        {
            static_cast<PxMaterial*>(m_material)->setDynamicFriction(m_friction_rolling);
        }
    }

    void Physics::SetRestitution(float restitution)
    {
        PhysicsSettings settings = GetSettings();
        settings.restitution = restitution;
        settings.Validate();
        restitution = settings.restitution;
        if (m_restitution == restitution)
        {
            return;
        }

        m_restitution = restitution;
        if (m_material)
        {
            static_cast<PxMaterial*>(m_material)->setRestitution(m_restitution);
        }
    }

    void Physics::SetLinearVelocity(const Vector3& velocity) const
    {
        if (m_body_type == BodyType::Controller)
        {
            return;
        }

        for (auto* body : m_actors)
        {
            if (!body)
            {
                continue;
            }

            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                if (dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC)
                {
                    continue;
                }
                dynamic->setLinearVelocity(PxVec3(velocity.x, velocity.y, velocity.z));
                m_pre_step_velocity = velocity;
                if (dynamic->getScene())
                {
                    dynamic->wakeUp();
                }
            }
        }
    }

    Vector3 Physics::GetLinearVelocity() const
    {
        if (m_body_type == BodyType::Controller)
        {
            if (m_controller)
            {
                // for controllers, return the stored velocity used for movement
                return m_velocity;
            }
            return Vector3::Zero;
        }

        if (m_actors.empty() || !m_actors[0])
        {
            return Vector3::Zero;
        }

        if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(m_actors[0])->is<PxRigidDynamic>())
        {
            PxVec3 velocity = dynamic->getLinearVelocity();
            return Vector3(velocity.x, velocity.y, velocity.z);
        }

        return Vector3::Zero;
    }

    Vector3 Physics::GetAngularVelocity() const
    {
        if (m_body_type == BodyType::Controller || m_actors.empty() || !m_actors[0])
        {
            return Vector3::Zero;
        }

        if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(m_actors[0])->is<PxRigidDynamic>())
        {
            PxVec3 velocity = dynamic->getAngularVelocity();
            return Vector3(velocity.x, velocity.y, velocity.z);
        }

        return Vector3::Zero;
    }

    void Physics::SetAngularVelocity(const Vector3& velocity) const
    {
        if (m_body_type == BodyType::Controller)
        {
            return;
        }

        for (auto* body : m_actors)
        {
            if (!body)
            {
                continue;
            }

            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                if (dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC)
                {
                    continue;
                }
                dynamic->setAngularVelocity(PxVec3(velocity.x, velocity.y, velocity.z));
                if (dynamic->getScene())
                {
                    dynamic->wakeUp();
                }
            }
        }
    }

    void Physics::ApplyForce(const Vector3& force, PhysicsForce mode) const
    {
        if (m_body_type == BodyType::Controller)
        {
            SP_LOG_WARNING("Don't call ApplyForce on a controller, call Move() instead");
            return;
        }

        for (auto* body : m_actors)
        {
            if (!body)
            {
                continue;
            }

            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                if (!dynamic->getScene() || (dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC))
                {
                    continue;
                }
                PxForceMode::Enum px_mode = (mode == PhysicsForce::Constant) ? PxForceMode::eFORCE : PxForceMode::eIMPULSE;
                dynamic->addForce(PxVec3(force.x, force.y, force.z), px_mode);
                dynamic->wakeUp();
            }
        }
    }

    void Physics::SetPositionLock(bool lock)
    {
        SetPositionLock(lock ? Vector3::One : Vector3::Zero);
    }

    void Physics::SetPositionLock(const Vector3& lock)
    {
        if (m_body_type == BodyType::Controller)
        {
            return;
        }

        m_position_lock = lock;
        for (auto* body : m_actors)
        {
            if (!body) continue;
            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                dynamic->setRigidDynamicLockFlags(build_lock_flags(m_position_lock, m_rotation_lock));
            }
        }
    }

    void Physics::SetRotationLock(bool lock)
    {
        SetRotationLock(lock ? Vector3::One : Vector3::Zero);
    }

    void Physics::SetRotationLock(const Vector3& lock)
    {
        if (m_body_type == BodyType::Controller)
        {
            return;
        }

        m_rotation_lock = lock;
        for (auto* body : m_actors)
        {
            if (!body) continue;
            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                dynamic->setRigidDynamicLockFlags(build_lock_flags(m_position_lock, m_rotation_lock));
            }
        }
    }

    void Physics::SetCenterOfMass(const Vector3& center_of_mass)
    {
        if (m_body_type == BodyType::Controller)
        {
            return;
        }

        m_center_of_mass = center_of_mass;
        for (auto* body : m_actors)
        {
            if (!body)
            {
                continue;
            }

            if (PxRigidDynamic* dynamic = static_cast<PxRigidActor*>(body)->is<PxRigidDynamic>())
            {
                if (m_center_of_mass != Vector3::Zero)
                {
                    PxVec3 p(m_center_of_mass.x, m_center_of_mass.y, m_center_of_mass.z);
                    PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass, &p);
                }
                else
                {
                    // update inertia with default center of mass (0,0,0)
                    PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass, nullptr);
                }
            }
        }
    }

    void Physics::SetBodyType(BodyType type)
    {
        if (m_body_type == type)
        {
            return;
        }

        // Controller parents determine the default camera during world resolution.
        if (m_body_type == BodyType::Controller || type == BodyType::Controller)
            World::InvalidateNonRenderEntityViews(GetEntity());
        else
            World::InvalidatePhysicsViews(GetEntity());
        m_body_type = type;

        // Procedural roads and sidewalks set their type during the main-thread
        // world commit. Let PreTick prepare their collision near the camera,
        // instead of blocking the loading frame on every distant road.
        if (m_is_static && StreamsGeometry() &&
            (ProgressTracker::IsLoading() || (m_distance_streaming && outside_collision_prepare_range(GetEntity()))))
        {
            Remove();
            ForgetCollisionBake();
            m_needs_creation = true;
            World::NotifyCollisionChanged(GetEntity());
            GetEntity()->RefreshPreTickGate();
            return;
        }
        Create();
    }

    void Physics::SetInstanceCapsule(float radius, float height)
    {
        m_instance_capsule_radius = radius;
        m_instance_capsule_height = height;
        if (m_body_type == BodyType::Capsule)
            Rebuild();
        else
            SetBodyType(BodyType::Capsule);
    }

    void Physics::SetUseConvexHull(bool enabled)
    {
        if (m_use_convex_hull == enabled)
        {
            return;
        }

        m_use_convex_hull = enabled;

        // the cooked shape is baked at create time, so the switch only takes effect on a rebuild
        if (m_body_type == BodyType::Mesh)
        {
            Create();
        }
    }

    void Physics::SetClothPinDirection(const Vector3& direction)
    {
        Vector3 normalized_direction = direction.LengthSquared() > 0.0001f ? direction.Normalized() : Vector3::Up;
        if (m_cloth_pin_direction == normalized_direction)
        {
            return;
        }

        m_cloth_pin_direction = normalized_direction;
        if (m_body_type == BodyType::Cloth)
        {
            Create();
        }
    }

    void Physics::SetClothWindVelocity(const Vector3& velocity)
    {
        if (velocity.IsFinite())
        {
            m_cloth_wind_velocity = velocity;
        }
    }

    void Physics::ClearClothWindVelocity()
    {
        if (m_cloth_wind_velocity)
        {
            m_cloth_wind_velocity.reset();
            m_cloth_refresh_wind = true;
        }
    }

    void Physics::SetClothPinBand(float fraction, float tolerance)
    {
        if (!isfinite(fraction) || !isfinite(tolerance) || fraction < 0.0f || fraction > 1.0f || tolerance < 0.0f || tolerance > 1.0f)
        {
            return;
        }

        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        if (m_cloth_band_fraction != fraction || m_cloth_band_tolerance != tolerance)
        {
            m_cloth_band_fraction  = fraction;
            m_cloth_band_tolerance = tolerance;
            UpdateClothPins();
        }
    }

    void Physics::ClearClothPinBand()
    {
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        if (m_cloth_band_fraction >= 0.0f)
        {
            m_cloth_band_fraction = -1.0f;
            UpdateClothPins();
        }
    }

    void Physics::SetClothPinScale(const Vector3& scale, const Vector3& guide)
    {
        if (!scale.IsFinite() || scale.x < 0.0f || scale.y < 0.0f || scale.z < 0.0f || !guide.IsFinite() || guide.LengthSquared() > 1.0f)
        {
            return;
        }
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        const bool rebuild = (guide == Vector3::Zero) != (m_cloth_pin_guide == Vector3::Zero);
        m_cloth_pin_scale = scale;
        m_cloth_pin_guide = guide;
        if (rebuild)
        {
            UpdateClothPins();
        }
    }

    void Physics::SetClothPinMode(ClothPinMode mode)
    {
        if (mode >= ClothPinMode::Max || m_cloth_pin_mode == mode)
        {
            return;
        }

        m_cloth_pin_mode = mode;
        if (m_body_type == BodyType::Cloth)
        {
            Create();
        }
    }

    bool Physics::IsGrounded() const
    {
        // only controller bodies support ground queries, avoid spamming a warning for other body types
        if (m_body_type != BodyType::Controller)
        {
            return false;
        }

        return m_cloth_supported || GetGroundEntity() != nullptr; // eCOLLISION_DOWN is not very reliable (it can flicker), so we use raycasting as a fallback
    }

    Entity* Physics::GetGroundEntity() const
    {
        // check if body is a controller
        if (m_body_type != BodyType::Controller)
        {
            SP_LOG_WARNING("this method is only applicable for controller bodies.");
            return nullptr;
        }

        PxRigidActor* actor = static_cast<PxRigidActor*>(GetGroundActor());
        return actor ? static_cast<Entity*>(actor->userData) : nullptr;
    }

    float Physics::ConsumeGroundYaw()
    {
        const float yaw = m_ground_yaw;
        m_ground_yaw    = 0.0f;
        return yaw;
    }

    void* Physics::GetGroundActor() const
    {
        if (m_body_type != BodyType::Controller || !m_controller)
        {
            return nullptr;
        }

        // get controller's current position
        PxController* controller = static_cast<PxController*>(m_controller);
        PxExtendedVec3 pos_ext   = controller->getPosition();
        PxVec3 pos               = PxVec3(static_cast<float>(pos_ext.x), static_cast<float>(pos_ext.y), static_cast<float>(pos_ext.z));

        // The ray starts at the capsule centre. A fixed standing-height ray
        // registers the floor throughout most of a short jump.
        const PxCapsuleController* capsule = static_cast<PxCapsuleController*>(controller);
        const float ray_length = capsule->getHeight() * 0.5f + capsule->getRadius() + 0.06f;
        PxVec3 ray_start       = pos;
        PxVec3 ray_dir         = PxVec3(0.0f, -1.0f, 0.0f);

        const PxU32 max_hits = 10;
        PxRaycastHit hit_buffer[max_hits];
        PxRaycastBuffer hit(hit_buffer, max_hits);

        PxQueryFilterData filter_data;
        filter_data.flags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC;

        PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
        if (!scene)
        {
            return nullptr;
        }

        // the ray starts inside the capsule, without a filter its own shape is the one blocking hit and hides the ground
        struct ground_filter : PxQueryFilterCallback
        {
            const PxRigidActor* ignore = nullptr;

            PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*, const PxRigidActor* actor, PxHitFlags&) override
            {
                return (actor == ignore) ? PxQueryHitType::eNONE : PxQueryHitType::eTOUCH;
            }

            PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&, const PxShape*, const PxRigidActor*) override
            {
                return PxQueryHitType::eTOUCH;
            }
        };
        ground_filter filter;
        filter.ignore      = controller->getActor();
        filter_data.flags |= PxQueryFlag::ePREFILTER;

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        scene->raycast(ray_start, ray_dir, ray_length, hit, PxHitFlag::eDEFAULT, filter_data, &filter);

        // touches come in no particular order, the ground is the nearest one
        PxRigidActor* ground = nullptr;
        float distance       = numeric_limits<float>::max();
        for (PxU32 i = 0; i < hit.nbTouches; ++i)
        {
            const PxRaycastHit& current_hit = hit.getTouch(i);
            if (current_hit.actor && current_hit.actor->userData && current_hit.distance < distance)
            {
                ground   = current_hit.actor;
                distance = current_hit.distance;
            }
        }

        return ground;
    }

    float Physics::ComputeVolume()
    {
        Vector3 scale = GetEntity()->GetScale();

        switch (m_body_type)
        {
            case BodyType::Box:
            {
                return scale.x * scale.y * scale.z;
            }
            case BodyType::Sphere:
            {
                float radius = GetSphereRadius();
                return (4.0f / 3.0f) * math::pi * radius * radius * radius;
            }
            case BodyType::Capsule:
            {
                return GetCapsuleVolume();
            }
            case BodyType::Mesh:
            case BodyType::MeshConvex:
            case BodyType::Cloth:
            {
                // approximate with the bounding box, extents are half size
                if (Render* render = GetEntity()->GetComponent<Render>())
                {
                    Vector3 extents = render->GetBoundingBox().GetExtents();
                    return extents.x * extents.y * extents.z * 8.0f;
                }
                return m_body_type == BodyType::Cloth ? 0.01f : 1.0f;
            }
            default:
            {
                return 0.0f;
            }
        }
    }

    float Physics::GetCapsuleVolume()
    {
        // total volume is the sum of the cylinder and two hemispheres
        const float radius = GetCapsuleRadius();
        const Vector3 scale = GetEntity()->GetScale();

        // cylinder volume: π * r² * h (clamp to avoid negative height)
        const float cylinder_height = max(0.0f, scale.y - 2.0f * radius);
        const float cylinder_volume = math::pi * radius * radius * cylinder_height;

        // sphere volume (two hemispheres = one full sphere): (4/3) * π * r³
        const float sphere_volume = (4.0f / 3.0f) * math::pi * radius * radius * radius;

        return cylinder_volume + sphere_volume;
    }

    float Physics::GetCapsuleRadius()
    {
        Vector3 scale = GetEntity()->GetScale();
        return max(scale.x, scale.z) * 0.5f;
    }

    float Physics::GetSphereRadius()
    {
        // the collider has to match the sphere that is drawn, the standard sphere is a unit radius mesh, twice the unit cube
        Vector3 scale      = GetEntity()->GetScale();
        float mesh_radius  = 0.5f;
        if (Render* render = GetEntity()->GetComponent<Render>())
        {
            const Vector3 extents = render->GetBoundingBoxMesh().GetExtents();
            if (extents.x > 0.0f && extents.y > 0.0f && extents.z > 0.0f)
            {
                mesh_radius = max(max(extents.x, extents.y), extents.z);
            }
        }
        return max(max(scale.x, scale.y), scale.z) * mesh_radius;
    }

    Vector3 Physics::GetControllerTopLocal() const
    {
        if (m_body_type != BodyType::Controller || !m_controller)
        {
            SP_LOG_WARNING("Only applicable for controller bodies.");
            return Vector3::Zero;
        }

        PxCapsuleController* controller = static_cast<PxCapsuleController*>(m_controller);
        float height                    = controller->getHeight();
        float radius                    = controller->getRadius();

        // eye level for an average adult sits about 0.15m below the top of the head, returned relative to the capsule center
        const float eye_offset_from_top = 0.13f;
        return Vector3(0.0f, (height * 0.5f) + radius - eye_offset_from_top, 0.0f);
    }

    void Physics::SetStatic(bool is_static)
    {
        // return if state hasn't changed
        if (m_is_static == is_static)
        {
            return;
        }

        // update static state
        World::InvalidatePhysicsViews(GetEntity());
        m_is_static    = is_static;
        m_is_kinematic = false; // statics can't be kinematic

        // preserve an already-cooked convex hull across static<->dynamic transitions (e.g. anchored shards detaching)
        if (m_mesh && m_mesh_is_convex && !m_precooked_convex_mesh)
        {
            m_precooked_convex_mesh = m_mesh;
            m_mesh                  = nullptr;
            m_mesh_is_convex        = false;
        }

        // recreate bodies to apply static/dynamic state
        Create();
    }

    void Physics::SetKinematic(bool is_kinematic)
    {
        // return if state hasn't changed
        if (m_is_kinematic == is_kinematic)
        {
            return;
        }

        // update kinematic state
        m_is_kinematic = is_kinematic;
        World::InvalidatePhysicsViews(GetEntity());
        m_is_static    = false; // kinematics require dynamic (non-static) bodies

        Create(); // recreate body to apply changes
    }

    void Physics::Move(const math::Vector3& offset)
    {
        if (m_body_type == BodyType::Controller && Engine::IsFlagSet(EngineMode::Playing))
        {
            if (!m_controller)
            {
                return;
            }

            PxCapsuleController* controller = static_cast<PxCapsuleController*>(m_controller);
            float delta_time = static_cast<float>(Timer::GetDeltaTimeSec());
            PxControllerFilters filters;
            filters.mFilterFlags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC;
            controller->move(PxVec3(offset.x, offset.y, offset.z), 0.001f, delta_time, filters);
        }
        else
        {
            GetEntity()->Translate(offset);
        }
    }

    void Physics::Jump(float speed)
    {
        if (m_body_type == BodyType::Controller && m_controller && m_velocity.y <= 0.0f && IsGrounded())
        {
            m_velocity.y = speed;
        }
    }

    void Physics::Crouch(bool crouch, bool animated)
    {
        if (m_body_type != BodyType::Controller || !m_controller || !Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        // resize the capsule
        PxCapsuleController* controller = static_cast<PxCapsuleController*>(m_controller);
        const float current_height      = controller->getHeight();
        // The captured crouch puts the eyes at 1.27 m. Keep the original clearance for free cameras.
        const float target_height       = crouch ? (animated ? 0.90f : crouch_height) : standing_height;
        const float delta_time          = static_cast<float>(Timer::GetDeltaTimeSec());
        const float speed               = 10.0f;
        const float lerped_height       = math::lerp(current_height, target_height, 1.0f - exp(-speed * delta_time));
        controller->resize(lerped_height);

        // ensure bottom of the capsule is touching the ground
        PxExtendedVec3 pos = controller->getPosition();
        GetEntity()->SetPosition(PhysicsWorld::ToWorldPosition(Vector3(static_cast<float>(pos.x), static_cast<float>(pos.y), static_cast<float>(pos.z))));
    }

    void Physics::SetBodyTransform(const Vector3& position, const Quaternion& rotation, bool reset_simulation)
    {
        // reset interpolation state to avoid lerping from old position to new teleport position
        m_interpolation_initialized = false;
        m_prev_position             = position;
        m_prev_rotation             = rotation;
        m_current_position          = position;
        m_current_rotation          = rotation;

        // for character controllers, use setPosition to teleport
        if (m_body_type == BodyType::Controller && m_controller)
        {
            PxController* controller = static_cast<PxController*>(m_controller);
            const Vector3 local = PhysicsWorld::ToPhysicsPosition(position);
            controller->setPosition(PxExtendedVec3(local.x, local.y, local.z));
            m_velocity = Vector3::Zero; // reset movement velocity
            return;
        }

        if (m_body_type == BodyType::Custom && m_custom_body &&
            m_custom_body->SetTransform(position, rotation, reset_simulation)) return;

        // for regular rigid bodies
        if (!m_actors.empty() && m_actors[0])
        {
            PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[0]);
            if (!m_static_instance_positions.empty())
                m_static_instance_positions[0] = position;
            PxTransform pose = to_px_transform(position, rotation);
            actor->setGlobalPose(pose);

            if (PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>())
            {
                dynamic->setLinearVelocity(PxVec3(0, 0, 0));
                dynamic->setAngularVelocity(PxVec3(0, 0, 0));
            }
        }
    }

    void Physics::SetMeshConvexSourceEntity(Entity* entity)
    {
        m_mesh_convex_source = entity;

        // if body type is already MeshConvex, recreate the physics shapes
        if (m_body_type == BodyType::MeshConvex)
        {
            Create();
        }
    }

    void Physics::Create()
    {
        struct ParticipationRefresh
        {
            Physics* physics;
            Entity* entity;
            ~ParticipationRefresh()
            {
                // rebuilt while inactive, the new actors must not collide until the entity is activated
                if (!entity->GetActive())
                {
                    physics->SetEntityActive(false);
                }
                if (physics->StreamsCollision()) World::NotifyCollisionChanged(entity);
                entity->RefreshPreTickGate();
            }
        } refresh{this, GetEntity()};
        // serializes the whole physx setup, the prefab path runs on loader workers and physx corrupts the scene on concurrent writes
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());

        // clear previous state
        Remove();

        // auto-detect body type if not explicitly set
        if (m_body_type == BodyType::Max)
        {
            m_body_type = DetectBodyType();
        }

        PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());

        // material - shared across all shapes (if multiple shapes are used)
        m_material = physics->createMaterial(m_friction, m_friction_rolling, m_restitution);

        // body/controller
        if (m_body_type == BodyType::Controller)
        {
            if (!CreateController())
            {
                return;
            }
        }
        else if (m_body_type == BodyType::Custom)
        {
            void* actor = EnsureCustomBody().Create();
            if (!actor) return;
            m_has_custom_actor = true;
            m_actors.assign(1, actor);
            m_actors_active.assign(1, true);
            m_actors_active_count = 1;
        }
        else if (m_body_type == BodyType::Cloth)
        {
            CreateCloth();
            return;
        }
        else if (m_body_type == BodyType::Heightfield)
        {
            // a terrain grid is never anything but immovable ground
            m_is_static    = true;
            m_is_kinematic = false;

            CreateHeightfield();
            if (!m_mesh)
            {
                return;
            }

            CreateBodies();
            m_scale_previous = GetEntity()->GetScale();
            return;
        }
        else if (m_body_type == BodyType::MeshConvex)
        {
            if (!CreateConvexCompound())
            {
                return;
            }
        }
        else
        {
            if (!CreateShapes())
            {
                return;
            }
        }

        // Keep all components for origin shifts, but only visit eligible bodies
        // when applying buoyancy on each physics step.
        if (!m_is_static && !m_is_kinematic && !m_actors.empty() &&
            m_body_type != BodyType::Controller && m_body_type != BodyType::Custom &&
            m_body_type != BodyType::Cloth && m_body_type != BodyType::Plane)
        {
            buoyancy::floating_bodies.push_back(this);
        }

        // register static waterline structures (pier pilings, rocks, seawalls) so interactive waves reflect off them
        if (m_is_static && m_actors.size() == 1 && GetEntity() &&
            m_body_type != BodyType::Heightfield && m_body_type != BodyType::Plane &&
            m_body_type != BodyType::Cloth && m_body_type != BodyType::Controller)
        {
            if (PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[0]))
            {
                const PxBounds3 bounds = actor->getWorldBounds();
                const PxVec3 dims      = bounds.getDimensions();
                if (!bounds.isEmpty() && dims.x <= 24.0f && dims.z <= 24.0f)
                {
                    const Vector3 origin = PhysicsWorld::GetOrigin();
                    OceanWakeObstacle obs;
                    obs.min_x     = bounds.minimum.x + origin.x;
                    obs.max_x     = bounds.maximum.x + origin.x;
                    obs.min_z     = bounds.minimum.z + origin.z;
                    obs.max_z     = bounds.maximum.z + origin.z;
                    obs.min_y     = bounds.minimum.y + origin.y;
                    obs.max_y     = bounds.maximum.y + origin.y;
                    obs.is_circle = m_body_type == BodyType::Sphere || m_body_type == BodyType::Capsule;
                    OceanWake::RegisterObstacle(GetEntity()->GetObjectId(), obs);
                }
            }
        }
    }

    // capsule character controller, false when creation failed and Create should stop
    bool Physics::CreateController()
    {
        PxScene* scene     = static_cast<PxScene*>(PhysicsWorld::GetScene());

        if (!controller_manager)
        {
            controller_manager = PxCreateControllerManager(*scene);
            if (!controller_manager)
            {
                SP_LOG_ERROR("Failed to create controller manager");
                return false;
            }
        }

        PxCapsuleControllerDesc desc;
        desc.radius           = controller_radius;
        desc.height           = standing_height;
        desc.climbingMode     = PxCapsuleClimbingMode::eEASY; // easier handling on steps/slopes
        desc.stepOffset       = 0.3f; // keep under half a meter for better stepping
        desc.slopeLimit       = cosf(60.0f * math::deg_to_rad); // 60° climbable slope
        desc.contactOffset    = 0.01f; // allows early contact without tunneling
        desc.upDirection      = PxVec3(0, 1, 0); // up is y
        desc.nonWalkableMode  = PxControllerNonWalkableMode::ePREVENT_CLIMBING_AND_FORCE_SLIDING;

        desc.reportCallback   = nullptr;
        desc.behaviorCallback = &controller_ride::behavior;

        // apply initial position
        const Vector3 pos = PhysicsWorld::ToPhysicsPosition(GetEntity()->GetPosition());
        desc.position      = PxExtendedVec3(pos.x, pos.y, pos.z);

        // assign material
        desc.material = static_cast<PxMaterial*>(m_material);

        // create controller
        m_controller = static_cast<PxControllerManager*>(controller_manager)->createController(desc);
        if (!m_controller)
        {
            SP_LOG_ERROR("failed to create capsule controller");
            static_cast<PxMaterial*>(m_material)->release();
            m_material = nullptr;
            return false;
        }

        // note: the controller internally references the material, so don't release m_material here
        // it will be released in Remove() when the controller is destroyed

        // tag the cct's internal actor so the simulation filter shader can
        // suppress contacts between the character controller and the vehicle
        PxRigidActor* cct_actor = static_cast<PxController*>(m_controller)->getActor();
        if (cct_actor)
        {
            tag_actor_shapes(cct_actor, 1);
        }

        {
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            if (find(cloth_registry::controllers.begin(), cloth_registry::controllers.end(), this) == cloth_registry::controllers.end())
            {
                cloth_registry::controllers.push_back(this);
            }
        }

        return true;
    }

    // vehicle chassis driven by the car simulation, false when creation failed and Create should stop

    // one actor with a convex hull per mesh in the source hierarchy, false when creation failed and Create should stop
    bool Physics::CreateConvexCompound()
    {
        PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());

        // compound shape built from convex hulls of entity hierarchy meshes
        // this walks all descendants of a source entity and creates a convex hull for each mesh

        Entity* source_entity = m_mesh_convex_source ? m_mesh_convex_source : GetEntity();
        if (!source_entity)
        {
            SP_LOG_ERROR("No source entity for MeshConvex body type");
            return false;
        }

        // collect all entities with render components in the hierarchy
        vector<Entity*> mesh_entities;
        mesh_entities.push_back(source_entity);
        source_entity->GetDescendants(&mesh_entities);

        // filter to only entities with render components
        vector<pair<Entity*, Render*>> render_entities;
        for (Entity* entity : mesh_entities)
        {
            if (Render* render = entity->GetComponent<Render>())
            {
                render_entities.push_back({entity, render});
            }
        }

        if (render_entities.empty())
        {
            SP_LOG_ERROR("No render entities found in hierarchy for MeshConvex");
            return false;
        }

        // create the rigid body at the physics entity's transform
        Vector3 body_pos = GetEntity()->GetPosition();
        Quaternion body_rot = GetEntity()->GetRotation();
        PxTransform body_pose = to_px_transform(body_pos, body_rot);

        PxRigidActor* actor = nullptr;
        if (IsStatic())
        {
            actor = physics->createRigidStatic(body_pose);
        }
        else
        {
            actor = physics->createRigidDynamic(body_pose);
            PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>();
            if (dynamic)
            {
                dynamic->setMass(m_mass);
                dynamic->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, !m_is_kinematic);
                dynamic->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, false);
                dynamic->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, m_is_kinematic);
                dynamic->setRigidDynamicLockFlags(build_lock_flags(m_position_lock, m_rotation_lock));
            }
        }

        if (!actor)
        {
            SP_LOG_ERROR("Failed to create rigid actor for MeshConvex");
            return false;
        }

        // cooking parameters for convex hull generation
        PxTolerancesScale px_scale;
        px_scale.length = 1.0f;
        Vector3 gravity = PhysicsWorld::GetGravity();
        px_scale.speed = sqrtf(gravity.x * gravity.x + gravity.y * gravity.y + gravity.z * gravity.z);
        PxCookingParams params(px_scale);
        params.convexMeshCookingType = PxConvexMeshCookingType::eQUICKHULL;
        params.meshPreprocessParams |= PxMeshPreprocessingFlag::eWELD_VERTICES;
        params.meshWeldTolerance = 0.00001f;
        params.gaussMapLimit = 32;

        PxInsertionCallback* insertion_callback = PxGetStandaloneInsertionCallback();
        PxMaterial* material = static_cast<PxMaterial*>(m_material);
        if (!insertion_callback || !material)
        {
            SP_LOG_ERROR("MeshConvex requires valid PhysX cooking and material state");
            actor->release();
            return false;
        }

        // inverse transform to convert world positions to body-local space
        Quaternion body_rot_inv = body_rot.Conjugate();

        int shapes_created = 0;
        for (const auto& render_entity : render_entities)
        {
            Entity* entity = render_entity.first;
            Render* render = render_entity.second;
            // get geometry
            vector<uint32_t> indices;
            vector<RHI_Vertex_PosTexNorTan> vertices;
            render->GetGeometry(&indices, &vertices);
            if (vertices.empty())
            {
                continue;
            }

            // compute the local transform of this entity relative to the physics body
            Vector3 entity_world_pos = entity->GetPosition();
            Quaternion entity_world_rot = entity->GetRotation();
            Vector3 entity_scale = entity->GetScale();

            // transform entity position to body-local space
            Vector3 local_pos = body_rot_inv * (entity_world_pos - body_pos);
            Quaternion local_rot = body_rot_inv * entity_world_rot;

            generated_cache::Hash hull_hash;
            hull_hash.Add(uint32_t{1});
            hull_hash.Add(uint32_t{PX_PHYSICS_VERSION});
            hull_hash.Add(entity_scale);
            hull_hash.Add(gravity);
            hull_hash.Add(vertices);
            hull_hash.Add(indices);
            const auto hull_path = generated_cache::Path(World::GetResourceDirectory(), "convex_compound", hull_hash.value);
            vector<uint8_t> cooked_hull;
            PxConvexMesh* convex_mesh = nullptr;
            if (generated_cache::Load(hull_path, hull_hash.value, cooked_hull) && !cooked_hull.empty())
            {
                PxDefaultMemoryInputData input(cooked_hull.data(), static_cast<PxU32>(cooked_hull.size()));
                convex_mesh = physics->createConvexMesh(input);
            }

            if (!convex_mesh)
            {
                // simplify geometry for physics (use moderate detail for convex hulls)
                const size_t max_convex_verts = 256; // physx limit
                if (vertices.size() > max_convex_verts)
                {
                    const size_t target_index_count = min<size_t>(indices.size(), max_convex_verts * 3);
                    geometry_processing::simplify(indices, vertices, target_index_count, false, false);
                }

                // convert vertices to physx format in entity-local space (with scale)
                vector<PxVec3> px_vertices;
                px_vertices.reserve(vertices.size());
                for (const auto& vertex : vertices)
                {
                    px_vertices.emplace_back(
                        vertex.pos[0] * entity_scale.x,
                        vertex.pos[1] * entity_scale.y,
                        vertex.pos[2] * entity_scale.z
                    );
                }
                PxVec3 minimum(PX_MAX_F32);
                PxVec3 maximum(-PX_MAX_F32);
                bool finite = true;
                for (const PxVec3& vertex : px_vertices)
                {
                    if (!vertex.isFinite())
                    {
                        finite = false;
                        break;
                    }
                    minimum.x = min(minimum.x, vertex.x);
                    minimum.y = min(minimum.y, vertex.y);
                    minimum.z = min(minimum.z, vertex.z);
                    maximum.x = max(maximum.x, vertex.x);
                    maximum.y = max(maximum.y, vertex.y);
                    maximum.z = max(maximum.z, vertex.z);
                }

                auto attach_box = [&](PxVec3 box_min, PxVec3 box_max) -> bool
                {
                    // thin or failed hulls still collide as a box
                    if (box_min.x > box_max.x)
                    {
                        const BoundingBox& mesh_aabb = render->GetBoundingBoxMesh();
                        if (mesh_aabb.IsInfinite())
                        {
                            return false;
                        }

                        const Vector3& mn = mesh_aabb.GetMin();
                        const Vector3& mx = mesh_aabb.GetMax();
                        const float x0 = mn.x * entity_scale.x;
                        const float x1 = mx.x * entity_scale.x;
                        const float y0 = mn.y * entity_scale.y;
                        const float y1 = mx.y * entity_scale.y;
                        const float z0 = mn.z * entity_scale.z;
                        const float z1 = mx.z * entity_scale.z;
                        box_min = PxVec3(min(x0, x1), min(y0, y1), min(z0, z1));
                        box_max = PxVec3(max(x0, x1), max(y0, y1), max(z0, z1));
                    }

                    const PxVec3 extent = box_max - box_min;
                    const float min_half = 0.005f;
                    const PxVec3 half(
                        max(extent.x * 0.5f, min_half),
                        max(extent.y * 0.5f, min_half),
                        max(extent.z * 0.5f, min_half)
                    );
                    const PxVec3 center(
                        (box_min.x + box_max.x) * 0.5f,
                        (box_min.y + box_max.y) * 0.5f,
                        (box_min.z + box_max.z) * 0.5f
                    );
                    const Vector3 offset = local_rot * Vector3(center.x, center.y, center.z);
                    const Vector3 box_pos = local_pos + offset;
                    PxBoxGeometry geometry(half.x, half.y, half.z);
                    PxShape* box_shape = physics->createShape(geometry, *material, true);
                    if (!box_shape)
                    {
                        return false;
                    }

                    PxTransform local_pose(
                        PxVec3(box_pos.x, box_pos.y, box_pos.z),
                        PxQuat(local_rot.x, local_rot.y, local_rot.z, local_rot.w)
                    );
                    box_shape->setLocalPose(local_pose);
                    box_shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                    actor->attachShape(*box_shape);
                    box_shape->release();
                    return true;
                };

                const PxVec3 extent = maximum - minimum;
                const bool degenerate =
                    !finite ||
                    px_vertices.size() < 4 ||
                    extent.x <= 0.000001f ||
                    extent.y <= 0.000001f ||
                    extent.z <= 0.000001f;
                if (degenerate)
                {
                    if (!finite)
                    {
                        minimum = PxVec3(1.0f);
                        maximum = PxVec3(-1.0f);
                    }
                    if (attach_box(minimum, maximum))
                    {
                        shapes_created++;
                    }
                    continue;
                }

                // create convex mesh
                PxConvexMeshDesc mesh_desc;
                mesh_desc.points.count = static_cast<PxU32>(px_vertices.size());
                mesh_desc.points.stride = sizeof(PxVec3);
                mesh_desc.points.data = px_vertices.data();
                mesh_desc.flags =
                    PxConvexFlag::eCOMPUTE_CONVEX |
                    PxConvexFlag::eSHIFT_VERTICES;
                mesh_desc.vertexLimit = 64;

                PxConvexMeshCookingResult::Enum condition;
                PxDefaultMemoryOutputStream output;
                if (PxCookConvexMesh(params, mesh_desc, output, &condition) && condition == PxConvexMeshCookingResult::eSUCCESS)
                {
                    cooked_hull.assign(output.getData(), output.getData() + output.getSize());
                    PxDefaultMemoryInputData input(cooked_hull.data(), static_cast<PxU32>(cooked_hull.size()));
                    convex_mesh = physics->createConvexMesh(input);
                    if (convex_mesh)
                    {
                        generated_cache::Save(hull_path, hull_hash.value, cooked_hull);
                    }
                }
                if (!convex_mesh)
                {
                    convex_mesh = PxCreateConvexMesh(params, mesh_desc, *insertion_callback, &condition);
                }
                if (!convex_mesh || condition != PxConvexMeshCookingResult::eSUCCESS)
                {
                    if (convex_mesh)
                    {
                        convex_mesh->release();
                    }
                    if (attach_box(minimum, maximum))
                    {
                        shapes_created++;
                    }
                    continue;
                }
            }

            // create shape with local pose relative to body
            PxConvexMeshGeometry geometry(convex_mesh);
            PxShape* shape = physics->createShape(geometry, *material, true);
            if (shape)
            {
                // set local pose to position this shape relative to body center
                PxTransform local_pose(
                    PxVec3(local_pos.x, local_pos.y, local_pos.z),
                    PxQuat(local_rot.x, local_rot.y, local_rot.z, local_rot.w)
                );
                shape->setLocalPose(local_pose);
                shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                actor->attachShape(*shape);
                shape->release(); // actor owns the shape now
                shapes_created++;
            }

            convex_mesh->release(); // shape holds its own reference
        }

        if (shapes_created == 0)
        {
            SP_LOG_WARNING(
                "No convex shapes were created for MeshConvex on '%s'",
                GetEntity() ? GetEntity()->GetObjectName().c_str() : "unknown"
            );
            actor->release();
            return false;
        }

        // update mass and inertia based on compound shape
        if (PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>())
        {
            if (m_center_of_mass != Vector3::Zero)
            {
                PxVec3 com(m_center_of_mass.x, m_center_of_mass.y, m_center_of_mass.z);
                PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass, &com);
            }
            else
            {
                PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass);
            }
        }

        actor->userData = reinterpret_cast<void*>(GetEntity());
        PhysicsWorld::AddActor(actor);

        m_actors.resize(1, nullptr);
        m_actors[0] = actor;
        m_actors_active.assign(1, true);
        m_actors_active_count = 1;

        SP_LOG_INFO("MeshConvex created: %d convex shapes from %zu entities", shapes_created, render_entities.size());

        return true;
    }

    void* Physics::CookConvexMeshFromPoints(const vector<Vector3>& points, uint32_t vertex_limit)
    {
        if (points.size() < 4)
        {
            return nullptr;
        }

        auto* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
        if (!physics)
        {
            return nullptr;
        }

        vector<PxVec3> px_points;
        px_points.reserve(points.size());
        for (const Vector3& p : points)
        {
            px_points.emplace_back(p.x, p.y, p.z);
        }

        PxTolerancesScale scale;
        scale.length = 1.0f;
        const Vector3 gravity = PhysicsWorld::GetGravity();
        scale.speed = sqrtf(gravity.x * gravity.x + gravity.y * gravity.y + gravity.z * gravity.z);

        PxCookingParams params(scale);
        params.convexMeshCookingType = PxConvexMeshCookingType::eQUICKHULL;
        params.gaussMapLimit         = 32;

        PxConvexMeshDesc desc;
        desc.points.count  = static_cast<PxU32>(px_points.size());
        desc.points.stride = sizeof(PxVec3);
        desc.points.data   = px_points.data();
        desc.flags         = PxConvexFlag::eCOMPUTE_CONVEX | PxConvexFlag::eFAST_INERTIA_COMPUTATION;
        desc.vertexLimit   = static_cast<PxU16>(clamp(vertex_limit, 8u, 255u));

        PxConvexMeshCookingResult::Enum condition = PxConvexMeshCookingResult::eFAILURE;
        PxDefaultMemoryOutputStream output;
        if (!PxCookConvexMesh(params, desc, output, &condition) || condition != PxConvexMeshCookingResult::eSUCCESS)
        {
            desc.flags |= PxConvexFlag::eQUANTIZE_INPUT;
            desc.quantizedCount = static_cast<PxU16>(clamp(vertex_limit, 8u, 64u));
            PxDefaultMemoryOutputStream retry_output;
            if (!PxCookConvexMesh(params, desc, retry_output, &condition) || condition != PxConvexMeshCookingResult::eSUCCESS)
            {
                return nullptr;
            }
            PxDefaultMemoryInputData input(retry_output.getData(), retry_output.getSize());
            return static_cast<void*>(physics->createConvexMesh(input));
        }

        PxDefaultMemoryInputData input(output.getData(), output.getSize());
        return static_cast<void*>(physics->createConvexMesh(input));
    }

    void Physics::ReleaseCookedConvexMesh(void* convex_mesh)
    {
        if (convex_mesh && PhysicsWorld::GetPhysics())
        {
            static_cast<PxConvexMesh*>(convex_mesh)->release();
        }
    }

    void Physics::SetPreCookedConvexMesh(void* convex_mesh)
    {
        if (m_precooked_convex_mesh && m_precooked_convex_mesh != convex_mesh)
        {
            ReleaseCookedConvexMesh(m_precooked_convex_mesh);
        }
        m_precooked_convex_mesh = convex_mesh;
    }

    // primitive shapes and triangle or convex meshes from the render component, false when creation failed and Create should stop
    namespace
    {
        std::mutex shared_transient_convex_mutex;
        std::unordered_map<uint64_t, PxConvexMesh*> shared_transient_convex_meshes;

        uint64_t make_transient_convex_key(const Render* render, const Vector3& scale)
        {
            const Mesh* mesh = render ? render->GetMesh() : nullptr;
            if (!mesh) return 0;
            generated_cache::Hash h;
            h.Add(mesh->GetObjectId());
            h.Add(render->GetSubMeshIndex());
            h.Add(mesh->GetVertexCount());
            h.Add(mesh->GetIndexCount());
            h.Add(scale.x);
            h.Add(scale.y);
            h.Add(scale.z);
            return h.value;
        }
    }

    // One background read, shared by every body with the same bake. It owns bytes and a
    // PhysX reference only, never a scene object, so it can outlive the body that asked.
    struct CollisionRequest
    {
        enum class State : uint8_t { Pending, Ready, Failed };
        atomic<State> state{State::Pending};
        PxRefCounted* mesh = nullptr;
        ~CollisionRequest() { if (mesh) mesh->release(); }
    };

    namespace
    {
        // owner thread only
        unordered_map<uint64_t, weak_ptr<CollisionRequest>> collision_requests;

        PxRefCounted* read_collision_bake(const string& resources, uint64_t key, bool is_convex)
        {
            vector<uint8_t> cooked;
            if (!generated_cache::Load(generated_cache::Path(resources, "collision", key), key, cooked) || cooked.empty()) return nullptr;
            PxDefaultMemoryInputData input(cooked.data(), static_cast<PxU32>(cooked.size()));
            auto* px = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
            if (is_convex) return px->createConvexMesh(input);
            return px->createTriangleMesh(input);
        }

        void* collision_handle(PxRefCounted* mesh, bool is_convex)
        {
            return is_convex ? static_cast<void*>(static_cast<PxConvexMesh*>(mesh)) : static_cast<void*>(static_cast<PxTriangleMesh*>(mesh));
        }
    }

    bool Physics::IsCollisionBakeCurrent() const
    {
        Render* render = GetEntity()->GetComponent<Render>();
        return m_collision_bake && render && render->GetMesh() == m_collision_bake_mesh &&
            render->GetSubMeshIndex() == m_collision_bake_sub_mesh && GetEntity()->GetScale() == m_collision_bake_scale &&
            m_collision_bake_is_convex == (m_use_convex_hull || !(IsStatic() || IsKinematic()));
    }

    void Physics::PrefetchCollision()
    {
        if (!m_collision_bake || m_collision_request || !m_needs_creation) return;
        if (!IsCollisionBakeCurrent())
        {
            ForgetCollisionBake();
            return;
        }
        auto& shared = collision_requests[m_collision_bake];
        m_collision_request = shared.lock();
        if (m_collision_request) return;
        m_collision_request = make_shared<CollisionRequest>();
        shared = m_collision_request;
        ThreadPool::AddTask([request = weak_ptr<CollisionRequest>(m_collision_request), resources = World::GetResourceDirectory(),
            key = m_collision_bake, is_convex = m_collision_bake_is_convex]()
        {
            auto job = request.lock();
            if (!job) return;
            job->mesh = read_collision_bake(resources, key, is_convex);
            job->state.store(job->mesh ? CollisionRequest::State::Ready : CollisionRequest::State::Failed, memory_order_release);
        });
    }

    bool Physics::AdoptPrefetchedCollision()
    {
        if (!m_collision_request) return false;
        const auto state = m_collision_request->state.load(memory_order_acquire);
        if (state == CollisionRequest::State::Pending) return false;
        if (state == CollisionRequest::State::Ready && IsCollisionBakeCurrent())
        {
            m_collision_request->mesh->acquireReference();
            m_precooked_mesh           = collision_handle(m_collision_request->mesh, m_collision_bake_is_convex);
            m_precooked_mesh_is_convex = m_collision_bake_is_convex;
        }
        // a failed or outdated bake falls back to a normal cook
        ForgetCollisionBake();
        return m_precooked_mesh != nullptr;
    }

    void Physics::ClearSharedCollisionMeshes()
    {
        collision_requests.clear();
        std::lock_guard<std::mutex> lock(shared_transient_convex_mutex);
        for (auto& [key, mesh] : shared_transient_convex_meshes)
        {
            if (mesh)
            {
                mesh->release();
            }
        }
        shared_transient_convex_meshes.clear();
    }

    // One reference per unique cook lives until the last preparation slice. Components
    // keep independent references, so cancelling a load never leaves entity pointers here.
    struct CollisionPrewarm
    {
        struct Entry
        {
            mutex cook_mutex;
            uint64_t hint = 0, key = 0;
            PxRefCounted* mesh = nullptr;
            ~Entry() { if (mesh) mesh->release(); }
        };
        struct Hint { uint64_t source, key; };
        static constexpr uint64_t version = 1;
        const string resources = World::GetResourceDirectory();
        const filesystem::path path = generated_cache::Path(resources, "collision_sources", version);
        mutex entries_mutex;
        unordered_map<uint64_t, Entry> entries;

        CollisionPrewarm()
        {
            vector<Hint> hints;
            if (generated_cache::Load(path, version, hints))
            {
                entries.reserve(hints.size());
                for (const Hint& hint : hints) entries[hint.source].hint = hint.key;
            }
        }

        Entry& Find(uint64_t source)
        {
            lock_guard lock(entries_mutex);
            return entries[source];
        }
    };

    void Physics::FinishPrewarm(shared_ptr<CollisionPrewarm>& cache)
    {
        if (!cache) return;
        vector<CollisionPrewarm::Hint> hints;
        hints.reserve(cache->entries.size());
        bool changed = false;
        for (const auto& [source, entry] : cache->entries)
        {
            if (entry.key != entry.hint) changed = true;
            if (entry.key) hints.push_back({source, entry.key});
        }
        if (changed) generated_cache::Save(cache->path, CollisionPrewarm::version, hints);
        cache.reset();
    }

    static void prepare_collision_geometry(const vector<RHI_Vertex_PosTexNorTan>& vertices, const Vector3& scale,
                                           vector<uint32_t>& indices, vector<PxVec3>& px_vertices)
    {
        // convert vertices to physx format
        px_vertices.reserve(vertices.size());
        for (const auto& vertex : vertices)
        {
            px_vertices.emplace_back(vertex.pos[0] * scale.x, vertex.pos[1] * scale.y, vertex.pos[2] * scale.z);
        }

        // remove degenerate triangles (zero/near-zero area) that would cause physx cooking to fail
        {
            const float area_epsilon = 1e-6f;
            vector<uint32_t> valid_indices;
            valid_indices.reserve(indices.size());

            for (size_t i = 0; i < indices.size(); i += 3)
            {
                const PxVec3& v0 = px_vertices[indices[i]];
                const PxVec3& v1 = px_vertices[indices[i + 1]];
                const PxVec3& v2 = px_vertices[indices[i + 2]];

                // compute triangle area via cross product
                PxVec3 edge1 = v1 - v0;
                PxVec3 edge2 = v2 - v0;
                float area   = edge1.cross(edge2).magnitude() * 0.5f;

                if (area > area_epsilon)
                {
                    valid_indices.push_back(indices[i]);
                    valid_indices.push_back(indices[i + 1]);
                    valid_indices.push_back(indices[i + 2]);
                }
            }

            indices = move(valid_indices);
        }
    }

    static PxCookingParams mesh_cooking_params(const Vector3& gravity, bool is_terrain_detail, float weld_tolerance)
    {
        // cooking parameters
        PxTolerancesScale _scale;
        _scale.length                          = 1.0f;                         // 1 unit = 1 meter
        _scale.speed                           = sqrtf(gravity.x * gravity.x + gravity.y * gravity.y + gravity.z * gravity.z); // magnitude of gravity vector
        PxCookingParams params(_scale);
        params.areaTestEpsilon                 = 0.06f * _scale.length * _scale.length;
        params.planeTolerance                  = 0.0007f;
        params.convexMeshCookingType           = PxConvexMeshCookingType::eQUICKHULL;
        params.suppressTriangleMeshRemapTable  = true;
        params.buildTriangleAdjacencies        = false;
        params.buildGPUData                    = false;
        params.midphaseDesc.mBVH34Desc.numPrimsPerLeaf = 8;
        // Procedural terrain detail chunks are already clean regular grids and cook at runtime while driving.
        if (is_terrain_detail)
        {
            params.meshPreprocessParams       |= PxMeshPreprocessingFlag::eDISABLE_CLEAN_MESH;
            params.meshPreprocessParams       |= PxMeshPreprocessingFlag::eDISABLE_ACTIVE_EDGES_PRECOMPUTE;
            params.midphaseDesc.mBVH34Desc.quantized = false;
        }
        else
        {
            params.meshPreprocessParams       |= PxMeshPreprocessingFlag::eWELD_VERTICES;
            params.meshWeldTolerance           = weld_tolerance;
        }
        params.meshAreaMinLimit                = 0.0f;
        params.meshEdgeLengthMaxLimit          = 500.0f;
        params.gaussMapLimit                   = 32;
        params.maxWeightRatioInTet             = FLT_MAX;
        return params;
    }

    static PxTriangleMeshDesc triangle_mesh_desc(const vector<PxVec3>& px_vertices, const vector<uint32_t>& indices)
    {
        PxTriangleMeshDesc mesh_desc;
        mesh_desc.points.count     = static_cast<PxU32>(px_vertices.size());
        mesh_desc.points.stride    = sizeof(PxVec3);
        mesh_desc.points.data      = px_vertices.data();
        mesh_desc.triangles.count  = static_cast<PxU32>(indices.size() / 3);
        mesh_desc.triangles.stride = 3 * sizeof(PxU32);
        mesh_desc.triangles.data   = indices.data();
        return mesh_desc;
    }

    struct TerrainDetailCook
    {
        uint64_t entity_id;
        Vector3 scale, gravity;
        vector<RHI_Vertex_PosTexNorTan> vertices;
        vector<uint32_t> indices;
        vector<uint8_t> cooked;
        atomic<bool> ready{false};
    };

    shared_ptr<const TerrainDetailCook> Physics::PrefetchTerrainDetail(Entity* child)
    {
        Render* render = child->GetComponent<Render>();
        if (!render || !render->HasFlag(RenderFlags::PreserveCollisionGeometry)) return nullptr;
        auto pending = make_shared<TerrainDetailCook>();
        pending->entity_id = child->GetObjectId();
        pending->scale = child->GetScale();
        pending->gravity = PhysicsWorld::GetGravity();
        render->GetGeometry(&pending->indices, &pending->vertices);
        if (pending->vertices.empty() || pending->indices.empty()) return nullptr;

        // Queued work expires with the terrain's slot. An in-flight cook owns
        // just its snapshot and bytes, never a scene object or PhysX mesh.
        ThreadPool::AddTask([request = weak_ptr<TerrainDetailCook>(pending)]()
        {
            auto job = request.lock();
            if (!job) return;
            if (job->indices.size() % 3 || any_of(job->indices.begin(), job->indices.end(),
                [&](uint32_t index) { return index >= job->vertices.size(); })) return;
            vector<PxVec3> points;
            vector<uint32_t> triangles = job->indices;
            prepare_collision_geometry(job->vertices, job->scale, triangles, points);
            if (triangles.empty()) return;
            const auto params = mesh_cooking_params(job->gravity, true, 0.001f);
            const auto desc = triangle_mesh_desc(points, triangles);
            PxDefaultMemoryOutputStream output;
            PxTriangleMeshCookingResult::Enum condition = PxTriangleMeshCookingResult::eFAILURE;
            if (PxCookTriangleMesh(params, desc, output, &condition) && condition == PxTriangleMeshCookingResult::eSUCCESS && output.getSize())
            {
                job->cooked.assign(output.getData(), output.getData() + output.getSize());
                job->ready.store(true, memory_order_release);
            }
        });
        return pending;
    }

    void* Physics::BuildCollisionMesh(bool& out_is_convex, CollisionPrewarm* cache, bool locate_only)
    {
        // needed before its background read finished
        if (!cache && m_collision_bake)
        {
            PxRefCounted* baked  = IsCollisionBakeCurrent() ? read_collision_bake(World::GetResourceDirectory(), m_collision_bake, m_collision_bake_is_convex) : nullptr;
            const bool is_convex = m_collision_bake_is_convex;
            ForgetCollisionBake();
            if (baked)
            {
                out_is_convex = is_convex;
                return collision_handle(baked, is_convex);
            }
        }

        const bool cook_convex  = m_use_convex_hull || !(IsStatic() || IsKinematic());
        const bool is_transient = GetEntity() && GetEntity()->IsTransient();
        out_is_convex           = cook_convex;
        m_cook_scale            = 0.0f;

        Render* render = GetEntity() ? GetEntity()->GetComponent<Render>() : nullptr;
        if (!render)
        {
            SP_LOG_ERROR("No Render component found for mesh shape");
            return nullptr;
        }

        // Fast runtime path for transient convex bodies (e.g. scattered trees/rocks, detaching shards):
        // Share cooked PxConvexMesh across identical mesh+scale instances (saves thousands of duplicate QuickHull cooks).
        uint64_t transient_key = 0;
        if (is_transient && cook_convex)
        {
            const Vector3 scale = GetEntity()->GetScale();
            transient_key = make_transient_convex_key(render, scale);
            if (transient_key != 0)
            {
                std::lock_guard<std::mutex> lock(shared_transient_convex_mutex);
                auto it = shared_transient_convex_meshes.find(transient_key);
                if (it != shared_transient_convex_meshes.end() && it->second)
                {
                    it->second->acquireReference();
                    return static_cast<void*>(it->second);
                }
            }
        }

        // Procedural road meshes share exact junction boundaries. Independent
        // simplification can tear those seams and remove flat collision patches.
        const bool preserve_geometry = GetEntity()->GetComponent<Spline>() || render->HasFlag(RenderFlags::PreserveCollisionGeometry);
        const float weld_tolerance = preserve_geometry ? 0.001f : 0.01f;
        const float volume_factor = clamp(render->GetBoundingBox().GetVolume() / 100000.0f, 0.0f, 1.0f);
        const bool is_terrain_detail = GetEntity()->GetObjectName().rfind("terrain_detail_", 0) == 0;
        // A thousand houses are a handful of models at a thousand sizes. Cook a model once per
        // power of two of its size, near enough to keep the tolerances in metres meaningful.
        Vector3 cook_scale     = GetEntity()->GetScale();
        float simplify_factor  = volume_factor;
        const float model_size = cbrtf(fabsf(cook_scale.x * cook_scale.y * cook_scale.z));
        if (!cook_convex && !is_terrain_detail && isfinite(model_size) && model_size > 1e-4f)
        {
            m_cook_scale       = exp2f(roundf(log2f(model_size)));
            cook_scale         = Vector3(m_cook_scale);
            const Vector3 size = render->GetBoundingBoxMesh().GetSize() * m_cook_scale;
            simplify_factor    = clamp(size.x * size.y * size.z / 100000.0f, 0.0f, 1.0f);
        }
        // Road shoulders, sidewalks and barriers are generated entities, but
        // their triangles are stable between loads. Only persist these during
        // world preparation. Live terrain chunks and transient hulls stay local.
        const bool use_disk_cache = !is_transient || (cache && !cook_convex && !is_terrain_detail);

        // Both keys cover the same cooking policy. The fast key uses the volume
        // factor since the exact post-weld index count isn't available until decode.
        generated_cache::Hash recipe;
        recipe.Add(uint32_t{2}); // bump when simplification or cooking settings change
        recipe.Add(uint32_t{PX_PHYSICS_VERSION});
        auto add_settings = [&](generated_cache::Hash& hash, auto simplification)
        {
            hash.Add(cook_scale);
            hash.Add(PhysicsWorld::GetGravity());
            hash.Add(simplification);
            hash.Add(preserve_geometry);
            if (preserve_geometry) hash.Add(weld_tolerance);
            hash.Add(cook_convex);
            hash.Add(render->HasInstancing());
        };

        vector<uint8_t> cooked;
        auto load_cooked = [&]() -> void*
        {
            if (cooked.empty()) return nullptr;
            PxDefaultMemoryInputData input(cooked.data(), static_cast<PxU32>(cooked.size()));
            auto* px = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
            return cook_convex ? static_cast<void*>(px->createConvexMesh(input))
                               : static_cast<void*>(px->createTriangleMesh(input));
        };

        CollisionPrewarm::Entry* entry = nullptr;
        unique_lock<mutex> cook_lock;
        auto share = [&](void* mesh, uint64_t key)
        {
            if (entry && mesh)
            {
                entry->key = key;
                if (cook_convex) entry->mesh = static_cast<PxConvexMesh*>(mesh);
                else entry->mesh = static_cast<PxTriangleMesh*>(mesh);
                entry->mesh->acquireReference();
            }
            return mesh;
        };
        if (cache && use_disk_cache && render->GetMesh())
        {
            if (const uint64_t geometry = render->GetMesh()->GetGeometryHash(render->GetSubMeshIndex()))
            {
                auto source = recipe;
                source.Add(geometry);
                source.Add(is_terrain_detail);
                add_settings(source, simplify_factor);
                entry = &cache->Find(source.value);
                cook_lock = unique_lock(entry->cook_mutex);
                if (entry->mesh)
                {
                    entry->mesh->acquireReference();
                    return cook_convex ? static_cast<void*>(static_cast<PxConvexMesh*>(entry->mesh))
                                       : static_cast<void*>(static_cast<PxTriangleMesh*>(entry->mesh));
                }
                if (locate_only && entry->hint && generated_cache::Contains(generated_cache::Path(cache->resources, "collision", entry->hint), entry->hint))
                {
                    entry->key                 = entry->hint;
                    m_collision_bake           = entry->hint;
                    m_collision_bake_is_convex = cook_convex;
                    m_collision_bake_mesh      = render->GetMesh();
                    m_collision_bake_sub_mesh  = render->GetSubMeshIndex();
                    m_collision_bake_scale     = GetEntity()->GetScale();
                    return nullptr;
                }
                // Reuse the existing bake only after its key, payload and PhysX decode validate.
                if (entry->hint && generated_cache::Load(generated_cache::Path(cache->resources, "collision", entry->hint), entry->hint, cooked))
                {
                    if (void* mesh = load_cooked()) return share(mesh, entry->hint);
                }
            }
        }

        // get geometry
        vector<uint32_t> indices;
        vector<RHI_Vertex_PosTexNorTan> vertices;
        render->GetGeometry(&indices, &vertices);
        if (vertices.empty() || indices.empty())
        {
            SP_LOG_ERROR("Empty vertex or index data for mesh shape");
            return nullptr;
        }

        // Compare the current inputs, not just the chunk ID. Edits, recycled meshes
        // and scale changes must all fall back to the live cook, without waiting.
        if (is_terrain_detail && preserve_geometry && !cook_convex && !use_disk_cache && GetEntity()->GetParent())
        {
            Terrain* terrain = GetEntity()->GetParent()->GetComponent<Terrain>();
            const auto job = terrain ? terrain->GetDetailCook() : nullptr;
            if (job && job->entity_id == GetEntity()->GetObjectId() && job->ready.load(memory_order_acquire) &&
                job->scale == GetEntity()->GetScale() && job->gravity == PhysicsWorld::GetGravity() &&
                job->vertices.size() == vertices.size() && job->indices == indices &&
                memcmp(job->vertices.data(), vertices.data(), vertices.size() * sizeof(vertices[0])) == 0)
            {
                PxDefaultMemoryInputData input(job->cooked.data(), job->cooked.size());
                auto* px = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
                SP_PROFILE_CPU_START("detail_chunk_prefetch_load");
                auto* prepared = px->createTriangleMesh(input);
                SP_PROFILE_CPU_END();
                if (prepared) return prepared;
            }
        }

        if (is_transient && cook_convex)
        {
            const Vector3 scale = GetEntity()->GetScale();
            vector<Vector3> scaled_points;
            scaled_points.reserve(vertices.size());
            for (const auto& vertex : vertices)
            {
                scaled_points.emplace_back(vertex.pos[0] * scale.x, vertex.pos[1] * scale.y, vertex.pos[2] * scale.z);
            }
            void* mesh = CookConvexMeshFromPoints(scaled_points, 32);
            if (!mesh)
            {
                SP_LOG_WARNING("Failed to cook transient convex mesh for '%s'", GetEntity()->GetObjectName().c_str());
                return nullptr;
            }
            if (transient_key != 0)
            {
                auto* convex = static_cast<PxConvexMesh*>(mesh);
                std::lock_guard<std::mutex> lock(shared_transient_convex_mutex);
                auto [it, inserted] = shared_transient_convex_meshes.emplace(transient_key, convex);
                if (inserted)
                {
                    convex->acquireReference(); // cache holds one reference, caller owns the returned reference
                }
            }
            return mesh;
        }

        const size_t min_index_count    = min<size_t>(indices.size(), 256);
        const size_t max_index_count    = 16'000;
        const size_t target_index_count = clamp<size_t>(static_cast<size_t>(indices.size() * simplify_factor), min_index_count, max_index_count);
        filesystem::path collision_path;
        void* mesh = nullptr;
        if (use_disk_cache)
        {
            recipe.Add(vertices);
            recipe.Add(indices);
            add_settings(recipe, target_index_count);
            collision_path = generated_cache::Path(World::GetResourceDirectory(), "collision", recipe.value);
            if ((!entry || entry->hint != recipe.value) && generated_cache::Load(collision_path, recipe.value, cooked))
                mesh = load_cooked();
        }

        if (!mesh)
        {
            if (!preserve_geometry)
                geometry_processing::simplify(indices, vertices, target_index_count, false, false);

            // warn if we hit the complexity cap (original mesh was very detailed)
            if (!preserve_geometry && indices.size() > max_index_count && target_index_count == max_index_count)
            {
                SP_LOG_WARNING("Mesh '%s' was simplified to %zu indices. It's still complex and may impact physics performance.", render->GetEntity()->GetObjectName().c_str(), target_index_count);
            }

            vector<PxVec3> px_vertices;
            prepare_collision_geometry(vertices, cook_scale, indices, px_vertices);

            if (indices.empty())
            {
                SP_LOG_WARNING("Mesh '%s' has no valid triangles after degenerate removal, skipping physics", GetEntity()->GetObjectName().c_str());
                return nullptr;
            }

            const auto params = mesh_cooking_params(PhysicsWorld::GetGravity(), is_terrain_detail, weld_tolerance);

            // triangle mesh for exact collision, hull when the caller asked for one or the body
            // is dynamic, physx cannot simulate a dynamic triangle mesh
            if (!cook_convex)
            {
                const auto mesh_desc = triangle_mesh_desc(px_vertices, indices);

                // create
                PxTriangleMeshCookingResult::Enum condition = PxTriangleMeshCookingResult::eFAILURE;
                if (is_terrain_detail && !use_disk_cache)
                {
                    // Streamed chunks never persist cooked bytes. Insert the cooked BVH directly.
                    auto* px = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
                    mesh = PxCreateTriangleMesh(params, mesh_desc, px->getPhysicsInsertionCallback(), &condition);
                }
                else
                {
                    PxDefaultMemoryOutputStream output;
                    if (PxCookTriangleMesh(params, mesh_desc, output, &condition) && condition == PxTriangleMeshCookingResult::eSUCCESS)
                    {
                        cooked.assign(output.getData(), output.getData() + output.getSize());
                        mesh = load_cooked();
                    }
                }
                if (!mesh || condition != PxTriangleMeshCookingResult::eSUCCESS)
                {
                    SP_LOG_ERROR("Failed to create triangle mesh for %s: %d", GetEntity()->GetObjectName().c_str(), condition);
                    if (mesh)
                    {
                        static_cast<PxTriangleMesh*>(mesh)->release();
                        mesh = nullptr;
                    }
                    return nullptr;
                }
            }
            else // convex hull
            {
                PxConvexMeshDesc mesh_desc;
                mesh_desc.points.count  = static_cast<PxU32>(px_vertices.size());
                mesh_desc.points.stride = sizeof(PxVec3);
                mesh_desc.points.data   = px_vertices.data();
                mesh_desc.flags         = PxConvexFlag::eCOMPUTE_CONVEX;
                // Instanced vegetation and rocks can have thousands of extreme
                // vertices. A bounded hull avoids PhysX's 255-polygon cooking
                // failure and keeps repeated prop colliders inexpensive.
                if (render->HasInstancing())
                    mesh_desc.vertexLimit = 64;

                // create
                PxConvexMeshCookingResult::Enum condition;
                auto cook = [&]()
                {
                    PxDefaultMemoryOutputStream output;
                    if (PxCookConvexMesh(params, mesh_desc, output, &condition) && condition == PxConvexMeshCookingResult::eSUCCESS)
                    {
                        cooked.assign(output.getData(), output.getData() + output.getSize());
                        mesh = load_cooked();
                    }
                };
                cook();
                if (render->HasInstancing() && condition == PxConvexMeshCookingResult::ePOLYGONS_LIMIT_REACHED)
                {
                    if (mesh) static_cast<PxConvexMesh*>(mesh)->release();
                    mesh_desc.flags |= PxConvexFlag::eQUANTIZE_INPUT;
                    mesh_desc.quantizedCount = 64;
                    mesh = nullptr;
                    cook();
                }
                if (!mesh || condition != PxConvexMeshCookingResult::eSUCCESS)
                {
                    SP_LOG_ERROR("Failed to create convex mesh: %d", condition);
                    if (mesh)
                    {
                        static_cast<PxConvexMesh*>(mesh)->release();
                        mesh = nullptr;
                    }
                    return nullptr;
                }
            }
            if (mesh && use_disk_cache)
            {
                generated_cache::Save(collision_path, recipe.value, cooked);
            }
        }

        return share(mesh, recipe.value);
    }

    void Physics::PrewarmMeshes(const vector<Physics*>& bodies, shared_ptr<CollisionPrewarm>& cache)
    {
        // Load time must not grow with the island. Only bodies near the camera read their
        // collision here, the rest remember their bake and stream it in on approach.
        struct Job
        {
            Physics* body;
            bool distant;
        };
        vector<Job> eligible;
        eligible.reserve(bodies.size());
        for (Physics* body : bodies)
        {
            if (!body || !body->m_needs_creation || body->m_body_type != BodyType::Mesh)
            {
                continue;
            }
            if (body->m_precooked_mesh || body->m_precooked_convex_mesh)
            {
                continue;
            }
            Entity* entity = body->GetEntity();
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            if (!render) continue;
            // Cook individual structures, roads and rivers in parallel while
            // their CPU geometry is resident. Keep generated scatter batches lazy.
            const bool distant = body->m_is_static && body->m_distance_streaming && outside_collision_prepare_range(entity);
            if (render->HasInstancing() && distant && entity->IsTransient())
                continue;
            eligible.push_back({body, distant});
        }

        // A sliced prewarm can leave one eligible body in a batch. ParallelLoop
        // runs it inline so the batch boundary cannot change which meshes are cooked.
        if (eligible.empty())
        {
            return;
        }

        if (!cache) cache = make_shared<CollisionPrewarm>();
        atomic<uint32_t> next_index{ 0 };
        const uint32_t total = static_cast<uint32_t>(eligible.size());
        ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
        {
            while (true)
            {
                const uint32_t idx = next_index.fetch_add(1, memory_order_relaxed);
                if (idx >= total)
                {
                    break;
                }
                Physics* body = eligible[idx].body;
                bool is_convex = false;
                if (void* mesh = body->BuildCollisionMesh(is_convex, cache.get(), eligible[idx].distant))
                {
                    body->m_precooked_mesh           = mesh;
                    body->m_precooked_mesh_is_convex = is_convex;
                }
            }
        }, total);
    }

    bool Physics::CreateShapes()
    {
        // mesh
        if (m_body_type == BodyType::Mesh)
        {
            const bool cook_convex = m_use_convex_hull || !(IsStatic() || IsKinematic());

            // Fast path: adopt a pre-cooked convex mesh (e.g. parallel-cooked destructible shard) with zero disk I/O
            if (cook_convex && m_precooked_convex_mesh)
            {
                m_mesh                  = m_precooked_convex_mesh;
                m_precooked_convex_mesh = nullptr;
                m_mesh_is_convex        = true;
                m_cook_scale            = 0.0f;
                CreateBodies();
                m_scale_previous = GetEntity()->GetScale();
                return true;
            }

            // Fast path: adopt a collision mesh pre-warmed in parallel during WorldPreparation
            if (m_precooked_mesh)
            {
                m_mesh           = m_precooked_mesh;
                m_precooked_mesh = nullptr;
                m_mesh_is_convex = m_precooked_mesh_is_convex;
                CreateBodies();
                m_scale_previous = GetEntity()->GetScale();
                return true;
            }

            bool is_convex = false;
            m_mesh = BuildCollisionMesh(is_convex);
            m_mesh_is_convex = is_convex;
            if (!m_mesh)
            {
                return false;
            }
        }

        CreateBodies();
        m_scale_previous = GetEntity()->GetScale();

        return true;
    }

    // Leave the actor at the instance root for streaming and origin shifts.
    // Only the shape is raised to put the lower hemisphere at ground level.
    static PxCapsuleGeometry instance_capsule(const Vector3& scale, float radius, float height)
    {
        const float r = clamp(radius * (fabsf(scale.x) + fabsf(scale.z)) * 0.5f, 0.01f, 1.0f);
        return PxCapsuleGeometry(r, max(0.05f, height * fabsf(scale.y) * 0.5f));
    }

    static PxTransform capsule_pose(float center)
    {
        return PxTransform(PxVec3(0, center, 0), PxQuat(PxHalfPi, PxVec3(0, 0, 1)));
    }

    void Physics::UpdateShapeGeometry()
    {
        Vector3 scale = GetEntity()->GetScale();
        if (scale == m_scale_previous)
        {
            return;
        }

        m_scale_previous = scale;

        for (uint32_t i = 0; i < static_cast<uint32_t>(m_actors.size()); i++)
        {
            PxRigidActor* actor = static_cast<PxRigidActor*>(m_actors[i]);
            if (!actor)
            {
                continue;
            }

            PxShape* shape = nullptr;
            if (actor->getNbShapes() == 0)
            {
                continue;
            }
            actor->getShapes(&shape, 1);
            if (!shape)
            {
                continue;
            }

            switch (m_body_type)
            {
                case BodyType::Box:
                    shape->setGeometry(PxBoxGeometry(scale.x * 0.5f, scale.y * 0.5f, scale.z * 0.5f));
                    break;
                case BodyType::Sphere:
                {
                    shape->setGeometry(PxSphereGeometry(GetSphereRadius()));
                    break;
                }
                case BodyType::Capsule:
                {
                    if (m_instance_capsule_radius > 0)
                    {
                        Render* render = GetEntity()->GetComponent<Render>();
                        if (render && i < render->GetInstanceCount())
                        {
                            const auto geometry = instance_capsule(render->GetInstance(i, true).GetScale(), m_instance_capsule_radius, m_instance_capsule_height);
                            shape->setGeometry(geometry);
                            shape->setLocalPose(capsule_pose(geometry.halfHeight));
                        }
                        break;
                    }
                    float radius      = max(scale.x, scale.z) * 0.5f;
                    float half_height = scale.y * 0.5f;
                    shape->setGeometry(PxCapsuleGeometry(radius, half_height));
                    break;
                }
                default:
                    break;
            }
        }
    }

    bool Physics::UpdateHeightfieldHoles(int32_t x0, int32_t z0, int32_t x1, int32_t z1)
    {
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        if (m_body_type != BodyType::Heightfield || !m_mesh_is_heightfield || !m_mesh)
            return false;

        Entity* entity = GetEntity();
        Terrain* terrain = entity->GetComponent<Terrain>();
        int tile_index = -1;
        if (!terrain && entity->GetParent())
        {
            terrain = entity->GetParent()->GetComponent<Terrain>();
            tile_index = Terrain::ParseTileIndex(entity);
        }
        if (!terrain || !terrain->HasHeightfield()) return false;

        auto* heightfield = static_cast<PxHeightField*>(m_mesh);
        const int32_t rows = static_cast<int32_t>(heightfield->getNbRows());
        const int32_t columns = static_cast<int32_t>(heightfield->getNbColumns());
        if (rows < 2 || columns < 2) return false;
        int32_t start_x = 0, start_z = 0;
        if (tile_index >= 0)
        {
            const uint32_t n = max(terrain->GetTileCountAxis(), 1u);
            start_x = ((static_cast<uint32_t>(tile_index) % n) * (terrain->GetDenseWidth() - 1)) / n;
            start_z = ((static_cast<uint32_t>(tile_index) / n) * (terrain->GetDenseHeight() - 1)) / n;
        }
        // PhysX rows run along terrain x, columns along z. Only cells, not the
        // shared final sample row/column, own triangle materials.
        int32_t row0 = max(x0 - start_x, 0), row1 = min(x1 - start_x, rows - 2);
        int32_t col0 = max(z0 - start_z, 0), col1 = min(z1 - start_z, columns - 2);
        if (row0 > row1 || col0 > col1) return true;
        row1 = max(row1, row0 + 1);
        col1 = max(col1, col0 + 1);
        const uint32_t patch_columns = col1 - col0 + 1;
        vector<PxHeightFieldSample> samples(static_cast<size_t>(row1 - row0 + 1) * patch_columns);
        bool changed = false;
        for (int32_t row = row0; row <= row1; ++row)
        {
            for (int32_t col = col0; col <= col1; ++col)
            {
                auto& sample = samples[static_cast<size_t>(row - row0) * patch_columns + col - col0];
                sample = heightfield->getSample(row, col);
                if (row == rows - 1 || col == columns - 1) continue;
                const PxU8 material = terrain->IsDetailCell(start_x + row, start_z + col) ? PxHeightFieldMaterial::eHOLE : 0;
                changed |= static_cast<PxU8>(sample.materialIndex0) != material || static_cast<PxU8>(sample.materialIndex1) != material;
                const bool tessellated = sample.tessFlag() != 0;
                sample.materialIndex0 = material;
                sample.materialIndex1 = material;
                if (tessellated) sample.setTessFlag();
            }
        }
        if (!changed) return true;
        PxHeightFieldDesc patch;
        patch.nbRows = row1 - row0 + 1;
        patch.nbColumns = patch_columns;
        patch.samples.data = samples.data();
        patch.samples.stride = sizeof(PxHeightFieldSample);
        // Heights and bounds are unchanged; shrinkBounds would rescan the entire tile.
        if (!heightfield->modifySamples(col0, row0, patch, false)) return false;
        for (void* handle : m_actors)
        {
            if (!handle) continue;
            auto* actor = static_cast<PxRigidActor*>(handle);
            vector<PxShape*> shapes(actor->getNbShapes());
            actor->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
            for (PxShape* shape : shapes)
            {
                if (shape->getGeometry().getType() == PxGeometryType::eHEIGHTFIELD)
                {
                    const auto geometry = static_cast<const PxHeightFieldGeometry&>(shape->getGeometry());
                    if (geometry.heightField == heightfield) shape->setGeometry(geometry);
                }
            }
        }
        return true;
    }

    namespace
    {
        struct PrefetchedHeightfield
        {
            uint64_t key = 0;
            vector<uint8_t> cooked;
            float height_centre = 0.0f;
            float height_scale  = 1.0f;
            bool valid = false;
        };
        const Terrain* prefetched_heightfield_terrain = nullptr;
        vector<PrefetchedHeightfield> prefetched_heightfields;
    }

    void Physics::PrefetchTerrainHeightfields(const Terrain* terrain)
    {
        ClearPrefetchedHeightfields();
        if (!terrain || !terrain->HasHeightfield()) return;

        const vector<Vector3>& positions = terrain->GetPositions();
        const uint32_t grid_width        = terrain->GetDenseWidth();
        const uint32_t grid_height       = terrain->GetDenseHeight();
        if (positions.size() < static_cast<size_t>(grid_width) * static_cast<size_t>(grid_height)) return;

        const uint32_t n = max(terrain->GetTileCountAxis(), 1u);
        const uint32_t tile_count = n * n;
        const string resources = World::GetResourceDirectory();
        prefetched_heightfield_terrain = terrain;
        prefetched_heightfields.resize(tile_count);

        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t tile_index = begin; tile_index < end; ++tile_index)
            {
                const uint32_t tx = tile_index % n;
                const uint32_t tz = tile_index / n;
                const uint32_t x_start = (tx * (grid_width - 1)) / n;
                const uint32_t z_start = (tz * (grid_height - 1)) / n;
                const uint32_t x_count = ((tx + 1) * (grid_width - 1)) / n - x_start + 1;
                const uint32_t z_count = ((tz + 1) * (grid_height - 1)) / n - z_start + 1;
                if (x_count < 2 || z_count < 2) continue;

                const vector<uint32_t> holes = terrain->CollectHeightfieldHoles(x_start, z_start, x_count, z_count);

                generated_cache::Hash cache_key;
                cache_key.Add(uint32_t(2)); cache_key.Add(uint32_t(PX_PHYSICS_VERSION));
                cache_key.Add(x_count); cache_key.Add(z_count);
                for (uint32_t z = 0; z < z_count; ++z)
                    cache_key.Bytes(positions.data() + size_t(z_start + z) * grid_width + x_start, size_t(x_count) * sizeof(Vector3));
                cache_key.Add(holes);

                auto& dst = prefetched_heightfields[tile_index];
                dst.key = cache_key.value;
                const auto cache_path = generated_cache::Path(resources, "heightfields", cache_key.value);
                vector<float> metadata;
                if (generated_cache::Load(cache_path, cache_key.value, dst.cooked, metadata) && !dst.cooked.empty() &&
                    metadata.size() == 2 && std::isfinite(metadata[0]) && std::isfinite(metadata[1]) && metadata[1] > 0)
                {
                    dst.height_centre = metadata[0];
                    dst.height_scale  = metadata[1];
                    dst.valid = true;
                    continue;
                }

                float height_min = positions[static_cast<size_t>(z_start) * grid_width + x_start].y;
                float height_max = height_min;
                for (uint32_t z = 0; z < z_count; ++z)
                {
                    const size_t source_row = static_cast<size_t>(z_start + z) * grid_width + x_start;
                    for (uint32_t x = 0; x < x_count; ++x)
                    {
                        const float height = positions[source_row + x].y;
                        height_min = min(height_min, height);
                        height_max = max(height_max, height);
                    }
                }
                const float height_centre = (height_max + height_min) * 0.5f;
                const float height_scale  = max((height_max - height_min) / 65534.0f, 1e-4f);
                const uint32_t sample_count = x_count * z_count;
                vector<PxHeightFieldSample> samples(sample_count);
                for (uint32_t z = 0; z < z_count; ++z)
                {
                    const size_t source_row = static_cast<size_t>(z_start + z) * grid_width + x_start;
                    for (uint32_t x = 0; x < x_count; ++x)
                    {
                        const float quantised = (positions[source_row + x].y - height_centre) / height_scale;
                        samples[x * z_count + z].height = static_cast<PxI16>(clamp(quantised, -32767.0f, 32767.0f));
                    }
                }
                for (uint32_t index : holes)
                {
                    samples[index].materialIndex0 = PxHeightFieldMaterial::eHOLE;
                    samples[index].materialIndex1 = PxHeightFieldMaterial::eHOLE;
                }

                PxHeightFieldDesc desc;
                desc.nbRows         = x_count;
                desc.nbColumns      = z_count;
                desc.format         = PxHeightFieldFormat::eS16_TM;
                desc.samples.data   = samples.data();
                desc.samples.stride = sizeof(PxHeightFieldSample);

                PxDefaultMemoryOutputStream output;
                if (PxCookHeightField(desc, output))
                {
                    dst.cooked.assign(output.getData(), output.getData() + output.getSize());
                    dst.height_centre = height_centre;
                    dst.height_scale  = height_scale;
                    dst.valid = true;
                    generated_cache::Save(cache_path, cache_key.value, dst.cooked, vector<float>{height_centre, height_scale});
                }
            }
        }, tile_count);
    }

    void Physics::ClearPrefetchedHeightfields()
    {
        prefetched_heightfield_terrain = nullptr;
        prefetched_heightfields.clear();
        prefetched_heightfields.shrink_to_fit();
    }

    void Physics::CreateHeightfield()
    {
        // the component sits on a tile child of the terrain, so each body covers only the slice of the
        // grid its tile draws, that keeps distance activation able to drop the ones far from the camera
        Entity* entity   = GetEntity();
        Terrain* terrain = entity->GetComponent<Terrain>();
        int tile_index   = -1;
        if (!terrain && entity->GetParent())
        {
            terrain    = entity->GetParent()->GetComponent<Terrain>();
            tile_index = Terrain::ParseTileIndex(entity);
        }

        if (!terrain || !terrain->HasHeightfield())
        {
            // a saved world can restore this component before the terrain has generated, the terrain
            // rebuilds the body itself once its grid exists
            SP_LOG_WARNING("a heightfield body needs a generated terrain component on itself or its parent");
            return;
        }

        const vector<Vector3>& positions = terrain->GetPositions();
        const uint32_t grid_width        = terrain->GetDenseWidth();  // samples along local x
        const uint32_t grid_height       = terrain->GetDenseHeight(); // samples along local z
        if (positions.size() < static_cast<size_t>(grid_width) * static_cast<size_t>(grid_height))
        {
            SP_LOG_ERROR("terrain grid holds fewer positions than its dimensions declare");
            return;
        }

        // the sample window, neighbouring tiles share their boundary row and column so the surfaces
        // meet without a seam and without overlapping each other
        uint32_t x_start = 0;
        uint32_t z_start = 0;
        uint32_t x_count = grid_width;
        uint32_t z_count = grid_height;
        if (tile_index >= 0)
        {
            const uint32_t n  = max(terrain->GetTileCountAxis(), 1u);
            const uint32_t tx = static_cast<uint32_t>(tile_index) % n;
            const uint32_t tz = static_cast<uint32_t>(tile_index) / n;

            x_start = (tx * (grid_width - 1)) / n;
            z_start = (tz * (grid_height - 1)) / n;
            x_count = ((tx + 1) * (grid_width - 1)) / n - x_start + 1;
            z_count = ((tz + 1) * (grid_height - 1)) / n - z_start + 1;
        }

        if (x_count < 2 || z_count < 2)
        {
            SP_LOG_WARNING("terrain tile %d is too small to build a heightfield from", tile_index);
            return;
        }

        if (tile_index >= 0 && terrain == prefetched_heightfield_terrain &&
            static_cast<size_t>(tile_index) < prefetched_heightfields.size() &&
            prefetched_heightfields[tile_index].valid)
        {
            auto& pre = prefetched_heightfields[tile_index];
            PxDefaultMemoryInputData input(pre.cooked.data(), static_cast<PxU32>(pre.cooked.size()));
            m_mesh = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics())->createHeightField(input);
            if (m_mesh)
            {
                m_mesh_is_heightfield = true;
                const TerrainGridMapping mapping = terrain->GetGridMapping();
                m_heightfield_scale_row          = mapping.scale_x;
                m_heightfield_scale_column       = mapping.scale_z;
                m_heightfield_scale_height       = pre.height_scale;
                m_heightfield_offset             = Vector3(
                    -mapping.offset_x + static_cast<float>(x_start) * mapping.scale_x,
                    pre.height_centre,
                    -mapping.offset_z + static_cast<float>(z_start) * mapping.scale_z
                );
                m_heightfield_offset.x -= entity->GetPositionLocal().x;
                m_heightfield_offset.z -= entity->GetPositionLocal().z;
                pre.cooked.clear();
                pre.cooked.shrink_to_fit();
                pre.valid = false;
                return;
            }
        }

        // cells under terrain detail pages are holes, the page meshes carry their own collision
        const vector<uint32_t> holes = terrain->CollectHeightfieldHoles(x_start, z_start, x_count, z_count);

        generated_cache::Hash cache_key;
        cache_key.Add(uint32_t(2)); cache_key.Add(uint32_t(PX_PHYSICS_VERSION));
        cache_key.Add(x_count); cache_key.Add(z_count);
        for (uint32_t z = 0; z < z_count; ++z)
            cache_key.Bytes(positions.data() + size_t(z_start + z) * grid_width + x_start, size_t(x_count) * sizeof(Vector3));
        cache_key.Add(holes);
        const auto cache_path = generated_cache::Path(World::GetResourceDirectory(), "heightfields", cache_key.value);
        vector<uint8_t> cooked;
        vector<float> metadata;
        float height_centre = 0, height_scale = 1;
        if (generated_cache::Load(cache_path, cache_key.value, cooked, metadata) && !cooked.empty() &&
            metadata.size() == 2 && std::isfinite(metadata[0]) && std::isfinite(metadata[1]) && metadata[1] > 0)
        {
            PxDefaultMemoryInputData input(cooked.data(), static_cast<PxU32>(cooked.size()));
            m_mesh = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics())->createHeightField(input);
            height_centre = metadata[0]; height_scale = metadata[1];
        }
        if (!m_mesh)
        {
            float height_min = positions[static_cast<size_t>(z_start) * grid_width + x_start].y;
            float height_max = height_min;
            for (uint32_t z = 0; z < z_count; z++)
            {
                const size_t source_row = static_cast<size_t>(z_start + z) * grid_width + x_start;
                for (uint32_t x = 0; x < x_count; x++)
                {
                    const float height = positions[source_row + x].y;
                    height_min         = min(height_min, height);
                    height_max         = max(height_max, height);
                }
            }

            // heights are int16, mapping the window's own range onto the full range keeps the step near a
            // millimetre, a fixed scale would cost metres of precision on a tall map
            height_centre = (height_max + height_min) * 0.5f;
            height_scale  = max((height_max - height_min) / 65534.0f, 1e-4f);

            // physx rows run along local x and columns along local z, the terrain grid is stored row major
            // in z, so the two indices swap on the way in
            const uint32_t sample_count = x_count * z_count;
            vector<PxHeightFieldSample> samples(sample_count);
            for (uint32_t z = 0; z < z_count; z++)
            {
                const size_t source_row = static_cast<size_t>(z_start + z) * grid_width + x_start;
                for (uint32_t x = 0; x < x_count; x++)
                {
                    const float quantised = (positions[source_row + x].y - height_centre) / height_scale;
                    samples[x * z_count + z].height = static_cast<PxI16>(clamp(quantised, -32767.0f, 32767.0f));
                }
            }

            for (uint32_t index : holes)
            {
                samples[index].materialIndex0 = PxHeightFieldMaterial::eHOLE;
                samples[index].materialIndex1 = PxHeightFieldMaterial::eHOLE;
            }

            PxHeightFieldDesc desc;
            desc.nbRows         = x_count;
            desc.nbColumns      = z_count;
            desc.format         = PxHeightFieldFormat::eS16_TM;
            desc.samples.data   = samples.data();
            desc.samples.stride = sizeof(PxHeightFieldSample);

            PxDefaultMemoryOutputStream output;
            if (PxCookHeightField(desc, output))
            {
                cooked.assign(output.getData(), output.getData() + output.getSize());
                PxDefaultMemoryInputData input(cooked.data(), static_cast<PxU32>(cooked.size()));
                m_mesh = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics())->createHeightField(input);
                if (m_mesh) generated_cache::Save(cache_path, cache_key.value, cooked, vector<float>{height_centre, height_scale});
        }
        if (!m_mesh) m_mesh = PxCreateHeightField(desc, *PxGetStandaloneInsertionCallback());
        }
        if (!m_mesh)
        {
            SP_LOG_ERROR("failed to create the terrain heightfield");
            return;
        }
        m_mesh_is_heightfield = true;

        // a physx grid grows out of its corner, so the shape is pushed back to where the window starts
        // in terrain space and then lifted to the middle of the height range
        const TerrainGridMapping mapping = terrain->GetGridMapping();
        m_heightfield_scale_row          = mapping.scale_x;
        m_heightfield_scale_column       = mapping.scale_z;
        m_heightfield_scale_height       = height_scale;
        m_heightfield_offset             = Vector3(
            -mapping.offset_x + static_cast<float>(x_start) * mapping.scale_x,
            height_centre,
            -mapping.offset_z + static_cast<float>(z_start) * mapping.scale_z
        );

        // the shape pose is relative to the tile entity, which already carries the tile's own offset
        if (tile_index >= 0)
        {
            m_heightfield_offset.x -= entity->GetPositionLocal().x;
            m_heightfield_offset.z -= entity->GetPositionLocal().z;
        }
    }

    void Physics::CreateBodies()
    {
        m_activation_valid = false;
        Render* render = GetEntity()->GetComponent<Render>();

        // determine instance count - use render if available, otherwise single instance
        const uint32_t instance_count = render ? render->GetInstanceCount() : 1;

        // create bodies and shapes
        m_actors.resize(instance_count, nullptr);
        m_actors_active.assign(instance_count, false);
        m_actors_active_count = 0;
        m_static_instance_positions.resize(IsStatic() && render && render->HasInstancing() ? instance_count : 0);
        CreateBodyRange(0, instance_count, true);
        m_instances_dirty = false;
    }

    void Physics::CreateBodyRange(uint32_t first, uint32_t end, bool defer_distant)
    {
        PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
        Render* render = GetEntity()->GetComponent<Render>();
        Camera* camera = World::GetCamera();
        const bool stream_static = IsStatic() && render && camera && m_distance_streaming;
        const Vector3 camera_position = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
        const Matrix& world = GetEntity()->GetMatrix();
        const bool has_instancing = render && render->HasInstancing();
        const bool world_pure_translation =
            fabsf(world.m00 - 1.0f) < 1e-5f && fabsf(world.m11 - 1.0f) < 1e-5f && fabsf(world.m22 - 1.0f) < 1e-5f &&
            fabsf(world.m01) < 1e-5f && fabsf(world.m02) < 1e-5f &&
            fabsf(world.m10) < 1e-5f && fabsf(world.m12) < 1e-5f &&
            fabsf(world.m20) < 1e-5f && fabsf(world.m21) < 1e-5f;
        const float wtx = world.m30;
        const float wty = world.m31;
        const float wtz = world.m32;
        // Leave small batches eager, including single waterline obstacles
        // whose bounds are registered immediately after construction.
        const bool lazy_instance = defer_distant && stream_static && has_instancing && end >= 32 && StreamsGeometry();
        for (uint32_t i = first; i < end; i++)
        {
            if (lazy_instance)
            {
                const Vector3 point = render->GetInstancePosition(i, world);
                if (Vector3::DistanceSquared(camera_position, point) > distance_deactivate_squared &&
                    !PhysicsWorld::IsCollisionRelevant(BoundingBox(point, point), distance_deactivate - distance_activate))
                    continue;
            }
            PxTransform pose;
            Vector3 inst_scale = Vector3::One;
            Vector3 inst_world_pos;
            if (has_instancing && world_pure_translation)
            {
                // Direct instance pose + scale without building and decomposing two 4x4 matrices per scattered prop
                const Instance& inst = render->GetInstanceData(i);
                inst_world_pos = Vector3(inst.position_x + wtx, inst.position_y + wty, inst.position_z + wtz);
                pose           = to_px_transform(inst_world_pos, inst.GetRotation());
                if (!m_static_instance_positions.empty())
                    m_static_instance_positions[i] = inst_world_pos;
                inst_scale     = Vector3(inst.scale_x, inst.scale_y, inst.scale_z);
            }
            else if (has_instancing)
            {
                const Instance& inst = render->GetInstanceData(i);
                const math::Matrix transform = render->GetInstance(i, true);
                pose           = to_px_transform(transform);
                if (!m_static_instance_positions.empty())
                    m_static_instance_positions[i] = transform.GetTranslation();
                inst_scale     = Vector3(inst.scale_x, inst.scale_y, inst.scale_z);
                inst_world_pos = render->GetInstancePosition(i, world);
            }
            else
            {
                pose = to_px_transform(world);
            }
            PxRigidActor* actor = nullptr;
            if (IsStatic())
            {
                actor = physics->createRigidStatic(pose);
            }
            else
            {
                actor = physics->createRigidDynamic(pose);
                PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>();
                if (dynamic)
                {
                    const bool is_transient_mesh = GetEntity() && GetEntity()->IsTransient() && m_body_type == BodyType::Mesh;
                    dynamic->setMass(m_mass);
                    // Speculative CCD prevents fast dynamic bodies/projectiles from tunneling inside the TGS solver
                    // without swept-CCD TOI=0 jamming against static triangle meshes or missing pre-solver velocities.
                    dynamic->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, !m_is_kinematic && !is_transient_mesh);
                    dynamic->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, false);
                    dynamic->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, m_is_kinematic);
                    dynamic->setRigidDynamicLockFlags(build_lock_flags(m_position_lock, m_rotation_lock));
                    if (is_transient_mesh)
                    {
                        const bool is_heavy_debris = m_mass >= 40.0f;
                        dynamic->setMaxDepenetrationVelocity(is_heavy_debris ? 1.6f : 2.2f);
                        dynamic->setLinearDamping(is_heavy_debris ? 0.24f : 0.12f);
                        dynamic->setAngularDamping(is_heavy_debris ? 0.55f : 0.25f);
                    }
                }
            }

            PxShape* shape       = nullptr;
            PxMaterial* material = static_cast<PxMaterial*>(m_material);
            switch (m_body_type)
            {
                case BodyType::Box:
                {
                    Vector3 scale = GetEntity()->GetScale();
                    PxBoxGeometry geometry(scale.x * 0.5f, scale.y * 0.5f, scale.z * 0.5f);
                    shape = physics->createShape(geometry, *material, true);
                    break;
                }
                case BodyType::Sphere:
                {
                    PxSphereGeometry geometry(GetSphereRadius());
                    shape = physics->createShape(geometry, *material, true);
                    break;
                }
                case BodyType::Plane:
                {
                    PxPlaneGeometry geometry;
                    shape = physics->createShape(geometry, *material, true);
                    shape->setLocalPose(PxTransform(PxVec3(0, 0, 0), PxQuat(PxHalfPi, PxVec3(0, 0, 1))));
                    break;
                }
                case BodyType::Capsule:
                {
                    const bool rooted = m_instance_capsule_radius > 0 && has_instancing;
                    const Vector3 scale = GetEntity()->GetScale();
                    const auto geometry = rooted ? instance_capsule(inst_scale, m_instance_capsule_radius, m_instance_capsule_height)
                                                 : PxCapsuleGeometry(max(scale.x, scale.z) * 0.5f, scale.y * 0.5f);
                    shape = physics->createShape(geometry, *material, true);
                    if (shape)
                        shape->setLocalPose(capsule_pose(rooted ? geometry.halfHeight : 0.0f));
                    break;
                }
                case BodyType::Mesh:
                {
                    if (m_mesh)
                    {
                        // must mirror the cooking branch in Create, the pointer is one or the other
                        const bool is_convex = m_use_convex_hull || !(IsStatic() || IsKinematic());

                        // per instance scale, a scattered prop varies size per copy and without this
                        // every instance collides at the size of the source mesh
                        const Vector3 scale = m_cook_scale > 0.0f ? inst_scale * GetEntity()->GetScale() / m_cook_scale : inst_scale;
                        PxMeshScale mesh_scale(PxVec3(scale.x, scale.y, scale.z)); // runtime transform, cheap for statics but not reflected in the baked shape (raycasts etc)

                        if (is_convex)
                        {
                            PxConvexMeshGeometry geometry(static_cast<PxConvexMesh*>(m_mesh), mesh_scale);
                            shape = physics->createShape(geometry, *material, true);
                        }
                        else
                        {
                            PxTriangleMeshGeometry geometry(static_cast<PxTriangleMesh*>(m_mesh), mesh_scale);
                            shape = physics->createShape(geometry, *material, true);
                        }
                    }
                    break;
                }
                case BodyType::Heightfield:
                {
                    if (m_mesh)
                    {
                        PxHeightFieldGeometry geometry(
                            static_cast<PxHeightField*>(m_mesh),
                            PxMeshGeometryFlags(),
                            m_heightfield_scale_height,
                            m_heightfield_scale_row,
                            m_heightfield_scale_column
                        );
                        shape = physics->createShape(geometry, *material, true);
                        shape->setLocalPose(PxTransform(PxVec3(m_heightfield_offset.x, m_heightfield_offset.y, m_heightfield_offset.z)));
                    }
                    break;
                }
            }

            if (shape)
            {
                shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                actor->attachShape(*shape);
                if (m_collision_tag != 0)
                {
                    tag_actor_shapes(actor, m_collision_tag);
                }
                // Off-centre buoyancy and contacts need the inertia of the attached geometry.
                if (PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>(); dynamic && (!m_is_kinematic || m_center_of_mass != Vector3::Zero))
                {
                    const PxVec3 center = to_px_vec3(m_center_of_mass);
                    PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, m_mass, m_center_of_mass != Vector3::Zero ? &center : nullptr);
                }
                shape->release(); // release shape reference (actor owns it now)
            }

            if (actor)
            {
                actor->userData = reinterpret_cast<void*>(GetEntity());
                // Match the first distance tick without first inserting the entire
                // tile into the broadphase and immediately removing distant copies.
                const Vector3 closest_point = stream_static
                    ? (has_instancing ? inst_world_pos
                                      : render->GetBoundingBox().GetClosestPoint(camera_position))
                    : camera_position;
                const BoundingBox interest_bounds = stream_static && !render->HasInstancing() ? render->GetBoundingBox() : BoundingBox(closest_point, closest_point);
                const bool in_range = !defer_distant || !stream_static || Vector3::DistanceSquared(camera_position, closest_point) <= distance_deactivate_squared || PhysicsWorld::IsCollisionRelevant(interest_bounds, distance_deactivate - distance_activate);
                if (in_range && !IsInstanceSuppressed(i))
                {
                    PhysicsWorld::AddActor(actor);
                    m_actors_active[i] = true;
                    ++m_actors_active_count;
                }
            }

            m_actors[i] = actor;
        }
    }

    // a scattered prop owns one actor per render instance, when the terrain hides, restores or snaps
    // instances the list changes size and the actors are rebuilt from the cooked shape already held in
    // m_mesh, going through Create would recook the hull for every drag step
    void Physics::RebuildInstanceActors()
    {
        // only the body types that CreateBodies lays out per instance
        switch (m_body_type)
        {
            case BodyType::Box:
            case BodyType::Sphere:
            case BodyType::Capsule:
            case BodyType::Plane:
            case BodyType::Mesh:
            case BodyType::Heightfield:
                break;
            default:
                return;
        }

        // never created, or the shape cook failed, there is nothing to lay out
        if (!m_material || !PhysicsWorld::GetScene())
        {
            return;
        }
        if ((m_body_type == BodyType::Mesh || m_body_type == BodyType::Heightfield) && !m_mesh)
        {
            return;
        }

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());

        // release the old set, distance activation may have already pulled some out of the scene
        kinematic::forget(this);
        for (auto* body : m_actors)
        {
            if (body)
            {
                PxRigidActor* actor = static_cast<PxRigidActor*>(body);
                PhysicsWorld::RemoveActor(actor);
                actor->release();
            }
        }
        m_actors.clear();
        m_static_instance_positions.clear();
        m_buoyancy_samples.clear();
        m_actors_active.clear();
        m_actors_active_count = 0;

        CreateBodies();
    }

    void Physics::CreateCloth()
    {
        Render* render = GetEntity()->GetComponent<Render>();
        if (!render)
        {
            SP_LOG_ERROR("Cloth requires a Render component");
            return;
        }

        // extract geometry from the render's mesh
        SP_PROFILE_CPU();
        vector<uint32_t> indices;
        vector<RHI_Vertex_PosTexNorTan> vertices;
        {
            ScopedTimeBlock block("cloth_read_geometry");
            render->GetGeometry(&indices, &vertices);
        }
        if (vertices.empty() || indices.empty())
        {
            SP_LOG_ERROR("Cloth mesh has no geometry");
            return;
        }

        Mesh* source_mesh = render->GetMesh();
        uint32_t source_sub_mesh_index = render->GetSubMeshIndex();
        shared_ptr<Mesh> cloth_mesh = make_shared<Mesh>();
        cloth_mesh->SetObjectName(source_mesh->GetObjectName());
        cloth_mesh->SetType(source_mesh->GetType());
        cloth_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
        cloth_mesh->ReserveSubMeshes(source_sub_mesh_index + 1);
        vector<RHI_Vertex_PosTexNorTan> cloth_mesh_vertices = vertices;
        vector<uint32_t> cloth_mesh_indices = indices;
        cloth_mesh->SetDynamic(true);
        {
            ScopedTimeBlock block("cloth_create_mesh");
            cloth_mesh->AddGeometry(cloth_mesh_vertices, cloth_mesh_indices, source_sub_mesh_index);
            cloth_mesh->CreateGpuBuffers();
        }
        render->SetMesh(cloth_mesh.get(), source_sub_mesh_index);
        m_cloth_mesh = move(cloth_mesh);

        // store the global geometry buffer offset so we can update vertices in-place later
        m_cloth_global_vertex_offset = render->GetVertexOffset();
        m_cloth_vertex_count         = render->GetVertexCount();

        // entity transform for converting local-space vertices to world space
        Vector3 entity_pos   = GetEntity()->GetPosition();
        Quaternion entity_rot = GetEntity()->GetRotation();
        Vector3 entity_scale  = GetEntity()->GetScale();

        // initialize particles from mesh vertices (local space, pre-scaled)
        m_cloth_particles.resize(vertices.size());
        for (size_t i = 0; i < vertices.size(); i++)
        {
            Vector3 local_pos(
                vertices[i].pos[0] * entity_scale.x,
                vertices[i].pos[1] * entity_scale.y,
                vertices[i].pos[2] * entity_scale.z
            );

            Vector3 world_pos = entity_pos + entity_rot * local_pos;

            m_cloth_particles[i].position          = world_pos;
            m_cloth_particles[i].previous_position = world_pos;
            m_cloth_particles[i].rest_local        = local_pos;
            m_cloth_particles[i].wind              = Vector3::Zero;
            m_cloth_particles[i].inverse_mass      = 1.0f;
            m_cloth_particles[i].pinned            = false;
        }

        // imported meshes duplicate vertices at seams and hard edges, weld the coincident ones so the cloth stays connected
        {
            const float weld_epsilon = 1e-4f;

            m_cloth_weld_map.resize(vertices.size());
            const float quantize = 1.0f / weld_epsilon;

            // sorted, equal positions sit side by side and the lowest index of each run is the canonical one
            const uint32_t particle_count = static_cast<uint32_t>(m_cloth_particles.size());
            vector<tuple<int32_t, int32_t, int32_t, uint32_t>> keys(particle_count);
            for (uint32_t i = 0; i < particle_count; i++)
            {
                const Vector3& pos = m_cloth_particles[i].position;
                keys[i] = make_tuple(static_cast<int32_t>(roundf(pos.x * quantize)), static_cast<int32_t>(roundf(pos.y * quantize)), static_cast<int32_t>(roundf(pos.z * quantize)), i);
            }
            sort(keys.begin(), keys.end());

            uint32_t canonical = 0;
            for (uint32_t k = 0; k < particle_count; k++)
            {
                const uint32_t i = get<3>(keys[k]);
                const bool same  = k > 0 && get<0>(keys[k]) == get<0>(keys[k - 1]) && get<1>(keys[k]) == get<1>(keys[k - 1]) && get<2>(keys[k]) == get<2>(keys[k - 1]);
                if (same)
                {
                    m_cloth_particles[i].inverse_mass = 0.0f; // slave: driven by canonical
                }
                else
                {
                    canonical = i;
                }
                m_cloth_weld_map[i] = canonical;
            }
        }

        // store triangle indices and original vertices for normal recalculation + tex/tan preservation
        m_cloth_indices = indices;
        m_cloth_base_vertices = vertices;

        // build distance constraints from triangle edges using welded (canonical) indices
        // so constraints span across uv seams and hard edges
        auto edge_key = [](uint32_t a, uint32_t b) -> uint64_t
        {
            if (a > b)
            {
                swap(a, b);
            }
            return (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b);
        };

        auto add_constraint = [this](vector<ClothConstraint>& constraints, uint32_t a, uint32_t b)
        {
            ClothConstraint c;
            c.index_a     = a;
            c.index_b     = b;
            c.rest_length = (m_cloth_particles[a].position - m_cloth_particles[b].position).Length();
            constraints.push_back(c);
        };

        // an edge remembers the vertex opposite to it in the first triangle, the second triangle on that edge
        // links the two opposite vertices, which is what resists folding along the edge
        unordered_map<uint64_t, uint32_t> edge_opposite;
        unordered_map<uint64_t, uint32_t> edge_uses;
        unordered_set<uint64_t> seen_bends;
        edge_opposite.reserve(indices.size() / 2);
        edge_uses.reserve(indices.size() / 2);
        seen_bends.reserve(indices.size() / 2);
        m_cloth_canonical_triangles.reserve(indices.size());
        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            uint32_t tri[3] = { m_cloth_weld_map[indices[i]], m_cloth_weld_map[indices[i + 1]], m_cloth_weld_map[indices[i + 2]] };
            if (tri[0] == tri[1] || tri[1] == tri[2] || tri[0] == tri[2])
            {
                continue;
            }
            m_cloth_canonical_triangles.insert(m_cloth_canonical_triangles.end(), { tri[0], tri[1], tri[2] });

            for (int e = 0; e < 3; e++)
            {
                uint32_t a        = tri[e];
                uint32_t b        = tri[(e + 1) % 3];
                uint32_t opposite = tri[(e + 2) % 3];

                uint64_t key = edge_key(a, b);
                edge_uses[key]++;
                auto it = edge_opposite.find(key);
                if (it == edge_opposite.end())
                {
                    edge_opposite.emplace(key, opposite);
                    add_constraint(m_cloth_constraints, a, b);
                }
                else if (it->second != opposite && seen_bends.insert(edge_key(it->second, opposite)).second)
                {
                    add_constraint(m_cloth_bend_constraints, it->second, opposite);
                }
            }
        }

        // pins, edge holds the vertices furthest along the pin direction (a flag's hoist, a curtain's rod), opposite edges
        // holds both extremes (a hammock), border holds every open edge (a trampoline) and none lets the cloth fall freely
        auto pin = [this](uint32_t i)
        {
            m_cloth_particles[i].authored_pin = true;
        };
        if (m_cloth_pin_mode == ClothPinMode::Edge || m_cloth_pin_mode == ClothPinMode::OppositeEdges)
        {
            float max_pin_projection = -FLT_MAX;
            float min_pin_projection = FLT_MAX;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                if (m_cloth_weld_map[i] == i)
                {
                    float projection   = Vector3::Dot(m_cloth_particles[i].position, m_cloth_pin_direction);
                    max_pin_projection = max(max_pin_projection, projection);
                    min_pin_projection = min(min_pin_projection, projection);
                }
            }

            const float pin_threshold = 0.05f;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                if (m_cloth_weld_map[i] != i)
                {
                    continue;
                }

                float projection = Vector3::Dot(m_cloth_particles[i].position, m_cloth_pin_direction);
                if (projection >= max_pin_projection - pin_threshold || (m_cloth_pin_mode == ClothPinMode::OppositeEdges && projection <= min_pin_projection + pin_threshold))
                {
                    pin(i);
                }
            }
        }
        else if (m_cloth_pin_mode == ClothPinMode::Border)
        {
            for (const auto& [key, uses] : edge_uses)
            {
                if (uses == 1)
                {
                    pin(static_cast<uint32_t>(key >> 32));
                    pin(static_cast<uint32_t>(key & 0xffffffffu));
                }
            }
        }

        // the component mass is the mass of the whole cloth, spread evenly over its particles
        m_cloth_canonical_count = 0;
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_weld_map.size()); i++)
        {
            if (m_cloth_weld_map[i] == i)
            {
                m_cloth_canonical_count++;
            }
        }

        m_cloth_released         = false;
        m_cloth_wind_cursor      = 0;
        m_cloth_entity_position  = GetEntity()->GetPosition();
        m_cloth_entity_rotation  = GetEntity()->GetRotation();
        m_cloth_stepped_position = m_cloth_entity_position;
        m_cloth_stepped_rotation = m_cloth_entity_rotation;
        UpdateClothPins();
        const uint32_t canonical_count = m_cloth_canonical_count;

        {
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            if (find(cloth_registry::cloths.begin(), cloth_registry::cloths.end(), this) == cloth_registry::cloths.end())
            {
                cloth_registry::cloths.push_back(this);
            }
            PhysicsWorld::RegisterStepCallback(&cloth_registry::cloths, [](float dt) { Physics::StepClothAll(dt); });
        }

        // the renderer may have already built this entity's blas without the update bit,
        // so invalidate it to force a rebuild with ALLOW_UPDATE_BIT on the next frame
        render->SetAllowBlasUpdate(true);
        render->InvalidateAccelerationStructure();

        SP_LOG_INFO("Cloth created: %u particles (%zu vertices, %u welded), %zu stretch and %zu bend constraints, %zu triangles",
            canonical_count, m_cloth_particles.size(), static_cast<uint32_t>(m_cloth_particles.size()) - canonical_count,
            m_cloth_constraints.size(), m_cloth_bend_constraints.size(), indices.size() / 3);
    }

    void Physics::UpdateClothPins()
    {
        if (m_cloth_particles.empty())
        {
            return; // a script may set the band before deferred mesh creation
        }

        // Measure the rest pose, so a moving fold never acquires or loses pins.
        const Vector3 axis = m_cloth_entity_rotation.Conjugate() * m_cloth_pin_direction;
        const bool band = m_cloth_band_fraction >= 0.0f;
        float low = FLT_MAX, high = -FLT_MAX;
        if (band)
        {
            for (const ClothParticle& p : m_cloth_particles)
            {
                const float projection = Vector3::Dot(axis, p.rest_local);
                low  = min(low, projection);
                high = max(high, projection);
            }
        }

        const float span         = band ? high - low : 0.0f;
        const float center       = band ? high - span * m_cloth_band_fraction : 0.0f;
        const float half_width   = span * m_cloth_band_tolerance;
        const float inverse_mass = static_cast<float>(max(m_cloth_canonical_count, 1u)) / max(m_mass, 0.001f);
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            if (m_cloth_weld_map[i] != i)
            {
                continue;
            }
            ClothParticle& p = m_cloth_particles[i];
            const bool pinned = p.authored_pin || (span > 0.0f && fabsf(Vector3::Dot(axis, p.rest_local) - center) <= half_width);
            if (pinned && !p.pinned && !m_cloth_released)
            {
                if (i == m_cloth_grab_index)
                {
                    ReleaseClothGrab();
                }
                p.position = m_cloth_entity_position + m_cloth_entity_rotation * (p.rest_local * m_cloth_pin_scale);
                p.previous_position = p.position;
            }
            p.pinned       = pinned;
            p.inverse_mass = ((pinned && !m_cloth_released) || i == m_cloth_grab_index) ? 0.0f : inverse_mass;
        }

        // long range attachments, a free particle may only drift a little further from its nearest pin than it rests, a few
        // solver passes cannot carry tension across a whole sheet, so a heavy body would stretch a hammock or a trampoline
        // into a deep funnel and sling itself back out
        m_cloth_tethers.clear();
        m_cloth_particle_tether.assign(m_cloth_particles.size(), UINT32_MAX);
        {
            vector<uint32_t> pins;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                if (m_cloth_weld_map[i] == i && m_cloth_particles[i].pinned)
                {
                    pins.push_back(i);
                }
            }

            if (pins.empty())
            {
                return;
            }

            // every particle looks at every pin, so the search is spread out and the results are gathered in order
            const uint32_t particle_count = static_cast<uint32_t>(m_cloth_particles.size());
            vector<ClothConstraint> nearest_pins(particle_count, ClothConstraint{ UINT32_MAX, 0, 0.0f });
            ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    if (m_cloth_weld_map[i] != i || m_cloth_particles[i].pinned)
                    {
                        continue;
                    }

                    // A gathered sheet can fold back on itself. For sliding pins
                    // follow the weave (U) first, then the closest pin along it.
                    const bool guided     = m_cloth_pin_guide != Vector3::Zero;
                    const float u         = guided ? m_cloth_base_vertices[i].get_uv().x : 0.0f;
                    float nearest_u       = FLT_MAX;
                    uint32_t nearest      = pins[0];
                    float nearest_squared = FLT_MAX;
                    for (uint32_t pin_index : pins)
                    {
                        const float du = guided ? fabsf(m_cloth_base_vertices[pin_index].get_uv().x - u) : 0.0f;
                        const float distance_squared = Vector3::DistanceSquared(m_cloth_particles[i].rest_local, m_cloth_particles[pin_index].rest_local);
                        if (du < nearest_u || (du == nearest_u && distance_squared < nearest_squared))
                        {
                            nearest_u       = du;
                            nearest_squared = distance_squared;
                            nearest         = pin_index;
                        }
                    }
                    nearest_pins[i] = { i, nearest, sqrtf(nearest_squared) };
                }
            }, particle_count);

            for (uint32_t i = 0; i < particle_count; i++)
            {
                if (nearest_pins[i].index_a != UINT32_MAX)
                {
                    m_cloth_particle_tether[i] = static_cast<uint32_t>(m_cloth_tethers.size());
                    m_cloth_tethers.push_back(nearest_pins[i]);
                }
            }
        }
    }

    namespace
    {
        struct ClothCollider
        {
            PxGeometryHolder geometry;
            PxTransform pose;
            PxBounds3 bounds;
            bool bounded = true;
            bool is_plane = false;
            PxVec3 plane_normal  = PxVec3(0.0f, 1.0f, 0.0f);
            float plane_distance = 0.0f;
            // a simulated body is solved together with the cloth as a moving proxy, its velocity change is handed back to physx
            PxRigidDynamic* body = nullptr;
            Physics* controller  = nullptr; // a character controller, the cloth moves a proxy of it and its next tick follows
            bool simulated       = false;   // body or controller
            PxVec3 base_position = PxVec3(0.0f);
            PxBounds3 base_bounds;
            PxVec3 offset         = PxVec3(0.0f);
            PxVec3 step_start     = PxVec3(0.0f);
            PxVec3 velocity       = PxVec3(0.0f);
            PxVec3 velocity_start = PxVec3(0.0f);
            float inverse_mass    = 0.0f;
            bool gravity          = true;
            PxVec3 ballistic      = PxVec3(0.0f); // where the proxy would be at the end of the step if no cloth touched it
            PxVec3 contact_sum    = PxVec3(0.0f);
            uint32_t contacts     = 0;

            void move_to(const PxVec3& new_offset)
            {
                offset     = new_offset;
                pose.p     = base_position + offset;
                bounds     = PxBounds3(base_bounds.minimum + offset, base_bounds.maximum + offset);
            }
        };

        vector<Physics*> cloth_proxies; // controllers some cloth gathered this step, physics mutex

        constexpr float cloth_thickness        = 0.03f;         // collision radius of each particle
        constexpr uint32_t cloth_max_colliders = 32;
        constexpr float cloth_air_density      = 1.225f;        // kg per cubic meter
        constexpr float cloth_max_air_speed    = 40.0f;         // keeps a near massless cloth from being blown apart
        constexpr uint32_t cloth_wind_slices   = 8;             // the wind field moves slowly, a slice of particles samples it per tick
        constexpr float cloth_reference_step   = 1.0f / 120.0f; // the step the iteration count is tuned for, finer steps converge with fewer
        constexpr float cloth_max_body_dv      = 8.0f;          // meters per second a body can gain from the cloth in one step
        constexpr float cloth_bounce_min_speed = 1.0f;          // meters per second, slower arrivals settle instead of jittering on the restitution
        constexpr float cloth_player_mass      = 80.0f;         // kilograms, for a character controller authored without a mass
        constexpr float cloth_still_speed      = 0.008f;        // meters per second, no particle of a settled cloth moves faster than this
        constexpr float cloth_still_duration   = 0.5f;          // seconds it has to stay that slow, a swing is also slow where it turns around
        constexpr float cloth_settle_limit     = 12.0f;         // seconds, a cloth that keeps creeping goes to sleep anyway
        constexpr float cloth_grab_max_step    = 0.1f;          // meters a held point moves per step, a flick of the mouse cannot tear the weave apart

        // two sided, the distance along the ray or a negative value on a miss
        float ray_triangle(const Vector3& origin, const Vector3& direction, const Vector3& a, const Vector3& b, const Vector3& c)
        {
            const Vector3 edge_1 = b - a;
            const Vector3 edge_2 = c - a;
            const Vector3 p      = Vector3::Cross(direction, edge_2);
            const float det      = Vector3::Dot(edge_1, p);
            if (fabsf(det) < 1e-9f)
            {
                return -1.0f;
            }

            const float inverse_det = 1.0f / det;
            const Vector3 s         = origin - a;
            const float u           = Vector3::Dot(s, p) * inverse_det;
            if (u < 0.0f || u > 1.0f)
            {
                return -1.0f;
            }

            const Vector3 q = Vector3::Cross(s, edge_1);
            const float v   = Vector3::Dot(direction, q) * inverse_det;
            if (v < 0.0f || u + v > 1.0f)
            {
                return -1.0f;
            }

            return Vector3::Dot(edge_2, q) * inverse_det;
        }
    }

    void Physics::TickCloth(bool is_playing)
    {
        if (m_cloth_particles.empty())
        {
            return;
        }

        // play starts from the authored shape, where the entity is now, and stopping puts it back for editing and saving
        if (is_playing != m_cloth_was_playing)
        {
            m_cloth_was_playing = is_playing;
            if (!is_playing)
            {
                ClearClothWindVelocity();
                SetClothPinScale(Vector3::One, Vector3::Zero);
                ClearClothPinBand();
            }
            ResetCloth();

            // back in the editor the cloth is the authored mesh again and its bounds follow the entity transform
            if (!is_playing)
            {
                if (Render* render = GetEntity()->GetComponent<Render>())
                {
                    render->ClearBoundingBoxOverride();
                }
            }
        }

        if (!is_playing || m_cloth_sleeping)
        {
            return;
        }

        // the cloth steps on the physics thread inside the fixed physics steps, it pins to the pose read here and never touches the entity
        m_cloth_entity_position = GetEntity()->GetPosition();
        m_cloth_entity_rotation = GetEntity()->GetRotation();

        // Publish a single air field before the fixed steps. Workers only read
        // particle samples, so a gust reaches the whole cloth in the same step.
        if (m_cloth_wind_velocity)
        {
            const Vector3 velocity = m_cloth_wind_enabled ? *m_cloth_wind_velocity : Vector3::Zero;
            for (ClothParticle& p : m_cloth_particles)
            {
                p.wind = velocity;
            }
        }
        else
        {
            const float time     = static_cast<float>(Timer::GetSimTimeSec());
            const uint32_t count = static_cast<uint32_t>(m_cloth_particles.size());
            const uint32_t slice = m_cloth_refresh_wind ? count : max(count / cloth_wind_slices, 1u);
            m_cloth_refresh_wind = false;
            for (uint32_t n = 0; n < slice; n++)
            {
                uint32_t i = (m_cloth_wind_cursor + n) % count;
                ClothParticle& p = m_cloth_particles[i];
                p.wind = m_cloth_wind_enabled ? World::SampleWind(p.position, time) : Vector3::Zero;
            }
            m_cloth_wind_cursor = (m_cloth_wind_cursor + slice) % count;
        }

        if (!m_cloth_stepped)
        {
            return;
        }
        m_cloth_stepped = false;

        // a diverged particle means the state is lost, start over from the rest shape rather than draw garbage
        for (const ClothParticle& p : m_cloth_particles)
        {
            if (!p.position.IsFinite() || fabsf(p.position.x) > 1e5f || fabsf(p.position.y) > 1e5f || fabsf(p.position.z) > 1e5f)
            {
                SP_LOG_WARNING("Cloth on %s diverged, resetting it", GetEntity()->GetObjectName().c_str());
                ResetCloth();
                return;
            }
        }

        SP_PROFILE_CPU_START("cloth_upload");
        UploadCloth();
        SP_PROFILE_CPU_END();

        // the pose just uploaded is the one it sleeps in, so nothing moves on the frame the simulation stops
        if (m_cloth_settling && (m_cloth_still_time >= cloth_still_duration || m_cloth_settle_time >= cloth_settle_limit))
        {
            m_cloth_settling = false;
            m_cloth_sleeping = true;
        }
    }

    void Physics::StepClothAll(float dt)
    {
        // runs inside every fixed physics step with the physx mutex held, right before physx integrates the same step,
        // so a body the cloth caught is exactly where the cloth left it when the next step starts
        static vector<Physics*> active;
        static vector<vector<ClothCollider>> colliders;
        active.clear();
        for (Physics* cloth : cloth_registry::cloths)
        {
            if (cloth->m_cloth_was_playing && !cloth->m_cloth_sleeping && !cloth->m_cloth_particles.empty())
            {
                active.push_back(cloth);
            }
        }
        if (active.empty())
        {
            return;
        }

        const uint32_t count = static_cast<uint32_t>(active.size());
        if (colliders.size() < count)
        {
            colliders.resize(count);
        }

        SP_PROFILE_CPU_START("cloth_gather");
        for (uint32_t i = 0; i < count; i++)
        {
            active[i]->GatherClothColliders(&colliders[i]);
        }
        SP_PROFILE_CPU_END();

        // each cloth only reads physx geometry and writes its own particles and proxies, so they all step side by side
        SP_PROFILE_CPU_START("cloth_simulate");
        ThreadPool::ParallelLoop([dt](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                active[i]->StepCloth(dt, colliders[i].data(), static_cast<uint32_t>(colliders[i].size()));
            }
        }, count);
        SP_PROFILE_CPU_END();

        for (uint32_t i = 0; i < count; i++)
        {
            active[i]->ApplyClothImpulses(dt, colliders[i].data(), static_cast<uint32_t>(colliders[i].size()));
            active[i]->m_cloth_stepped = true;
        }

        // the controller proxies fall and get pushed like the bodies physx integrates, the next controller tick takes the sum
        const Vector3 gravity_step = PhysicsWorld::GetGravity() * dt;
        for (Physics* proxy : cloth_proxies)
        {
            proxy->m_cloth_proxy_velocity += gravity_step + proxy->m_cloth_proxy_step_push;
            proxy->m_cloth_proxy_push     += proxy->m_cloth_proxy_step_push;
            proxy->m_cloth_proxy_offset   += proxy->m_cloth_proxy_velocity * dt;
            proxy->m_cloth_proxy_step_push = Vector3::Zero;
        }
        cloth_proxies.clear();
    }

    void Physics::GatherClothColliders(void* colliders_data)
    {
        // the shapes the cloth can touch this step, the floor, props, the player
        vector<ClothCollider>& colliders = *static_cast<vector<ClothCollider>*>(colliders_data);
        colliders.clear();

        PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
        if (!scene)
        {
            return;
        }

        Vector3 bounds_min = Vector3(FLT_MAX, FLT_MAX, FLT_MAX);
        Vector3 bounds_max = Vector3(-FLT_MAX, -FLT_MAX, -FLT_MAX);
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            if (m_cloth_weld_map[i] == i)
            {
                bounds_min = Vector3::Min(bounds_min, m_cloth_particles[i].position);
                bounds_max = Vector3::Max(bounds_max, m_cloth_particles[i].position);
            }
        }

        // physx keeps its origin near the camera, the cloth lives in world space, so every pose is moved into world space
        const PxVec3 origin  = to_px_vec3(PhysicsWorld::GetOrigin());
        const float margin   = 0.5f;
        const Vector3 center = PhysicsWorld::ToPhysicsPosition((bounds_min + bounds_max) * 0.5f);
        const Vector3 half   = (bounds_max - bounds_min) * 0.5f + Vector3(margin, margin, margin);

        PxOverlapHit hits[cloth_max_colliders];
        PxOverlapBuffer buffer(hits, cloth_max_colliders);
        PxQueryFilterData filter(PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC | PxQueryFlag::eNO_BLOCK);

        scene->overlap(PxBoxGeometry(half.x, half.y, half.z), PxTransform(PxVec3(center.x, center.y, center.z)), buffer, filter);
        for (PxU32 i = 0; i < buffer.nbTouches; i++)
        {
            const PxOverlapHit& hit = buffer.getTouch(i);
            if (!hit.shape || !hit.actor || (hit.shape->getFlags() & PxShapeFlag::eTRIGGER_SHAPE))
            {
                continue;
            }

            ClothCollider& collider = colliders.emplace_back();
            collider.geometry.storeAny(hit.shape->getGeometry());
            collider.pose     = PxShapeExt::getGlobalPose(*hit.shape, *hit.actor);
            collider.pose.p  += origin;
            collider.is_plane = collider.geometry.getType() == PxGeometryType::ePLANE;
            collider.bounded  = !collider.is_plane && PxGeometryQuery::computeGeomBounds(collider.bounds, collider.geometry.any(), collider.pose, cloth_thickness);
            if (collider.is_plane)
            {
                // a physx plane is x > 0 in its own frame
                collider.plane_normal   = collider.pose.q.getBasisVector0();
                collider.plane_distance = collider.plane_normal.dot(collider.pose.p);
            }
            if (PxRigidDynamic* dynamic = hit.actor->is<PxRigidDynamic>())
            {
                // cloth attached to a moving parent (e.g. a vehicle whip flag) must not apply reaction impulses back onto its own ancestor body
                bool is_ancestor_body = false;
                if (Entity* hit_entity = static_cast<Entity*>(hit.actor->userData))
                {
                    for (Entity* p = GetEntity() ? GetEntity()->GetParent() : nullptr; p; p = p->GetParent())
                    {
                        if (p == hit_entity)
                        {
                            is_ancestor_body = true;
                            break;
                        }
                    }
                }

                if (!is_ancestor_body && !(dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC) && collider.bounded && dynamic->getInvMass() > 0.0f)
                {
                    collider.body           = dynamic;
                    collider.simulated      = true;
                    collider.base_position  = collider.pose.p;
                    collider.base_bounds    = collider.bounds;
                    collider.velocity       = dynamic->getLinearVelocity();
                    collider.velocity_start = collider.velocity;
                    collider.inverse_mass   = dynamic->getInvMass();
                    collider.gravity        = !(dynamic->getActorFlags() & PxActorFlag::eDISABLE_GRAVITY);
                }
                else if (collider.bounded)
                {
                    // the player's capsule is kinematic to physx, to the cloth it is a heavy body, so it can sink into a
                    // trampoline and be thrown back out, the steps of a frame carry a proxy of it along with its velocity
                    for (Physics* physics : cloth_registry::controllers)
                    {
                        if (!physics->m_controller || !physics->m_enabled || static_cast<PxController*>(physics->m_controller)->getActor() != hit.actor)
                        {
                            continue;
                        }

                        if (!physics->m_cloth_proxy_started)
                        {
                            physics->m_cloth_proxy_started   = true;
                            physics->m_cloth_proxy_velocity  = physics->m_velocity;
                            physics->m_cloth_proxy_offset    = Vector3::Zero;
                            physics->m_cloth_proxy_push      = Vector3::Zero;
                            physics->m_cloth_proxy_step_push = Vector3::Zero;
                        }

                        const PxVec3 offset     = to_px_vec3(physics->m_cloth_proxy_offset);
                        collider.pose.p        += offset;
                        collider.bounds         = PxBounds3(collider.bounds.minimum + offset, collider.bounds.maximum + offset);
                        collider.controller     = physics;
                        collider.simulated      = true;
                        collider.base_position  = collider.pose.p;
                        collider.base_bounds    = collider.bounds;
                        collider.velocity       = to_px_vec3(physics->m_cloth_proxy_velocity);
                        collider.velocity_start = collider.velocity;
                        collider.inverse_mass   = 1.0f / (physics->m_mass > 1.0f ? physics->m_mass : cloth_player_mass);
                        collider.gravity        = true;
                        if (find(cloth_proxies.begin(), cloth_proxies.end(), physics) == cloth_proxies.end())
                        {
                            cloth_proxies.push_back(physics);
                        }
                        break;
                    }
                }
            }
        }
    }

    void Physics::ApplyClothImpulses(float dt, void* colliders_data, uint32_t collider_count)
    {
        // the cloth moved each body proxy out of the weave, the velocity change that lands the body where its proxy ended up
        // is handed to physx, which integrates it right after, an impact also gets the cloth's restitution back so a
        // trampoline throws a crate while a hammock just cradles a ball
        ClothCollider* colliders = static_cast<ClothCollider*>(colliders_data);
        const PxVec3 origin      = to_px_vec3(PhysicsWorld::GetOrigin());
        const float restitution  = clamp(m_restitution, 0.0f, 1.0f);
        for (uint32_t c = 0; c < collider_count; c++)
        {
            ClothCollider& collider = colliders[c];
            if (!collider.simulated || collider.contacts == 0 || (collider.body && !collider.body->getScene()))
            {
                continue;
            }

            PxVec3 delta_velocity = (collider.offset - collider.ballistic) / dt;
            const float stop      = delta_velocity.magnitude();
            if (stop > 1e-6f)
            {
                const PxVec3 normal  = delta_velocity / stop;
                // a controller sinks the sheet all the way, its spring back is already the whole bounce
                const float incoming = -collider.velocity_start.dot(normal);
                if (!collider.controller && incoming > cloth_bounce_min_speed)
                {
                    delta_velocity += normal * (min(stop, incoming) * restitution);
                }
            }

            const float speed = delta_velocity.magnitude();
            if (speed > cloth_max_body_dv)
            {
                delta_velocity *= cloth_max_body_dv / speed;
            }

            if (collider.controller)
            {
                collider.controller->m_cloth_proxy_step_push += Vector3(delta_velocity.x, delta_velocity.y, delta_velocity.z);
                continue;
            }

            // every push on a sphere points at its center, the averaged contact point would only add spin it never had
            if (collider.geometry.getType() == PxGeometryType::eSPHERE)
            {
                collider.body->addForce(delta_velocity, PxForceMode::eVELOCITY_CHANGE);
                continue;
            }

            const PxVec3 point = collider.contact_sum / static_cast<float>(collider.contacts) - origin;
            PxRigidBodyExt::addForceAtPos(*collider.body, delta_velocity / collider.inverse_mass, point, PxForceMode::eIMPULSE);
        }
    }

    void Physics::StepCloth(float dt, void* colliders_data, uint32_t collider_count)
    {
        ClothCollider* colliders = static_cast<ClothCollider*>(colliders_data);
        // Existing cloth damping is the fraction of velocity lost over 5 ms.
        const float damping            = powf(1.0f - m_cloth_damping, dt / 0.005f);
        const Vector3 gravity_step     = PhysicsWorld::GetGravity() * (dt * dt);
        const uint32_t iterations      = max(2u, static_cast<uint32_t>(ceilf(static_cast<float>(m_cloth_iterations) * dt / cloth_reference_step)));

        // pinned particles ride along with the entity, so moving or spinning it drags the rest of the cloth behind it
        if (!m_cloth_released)
        {
            m_cloth_stepped_position = m_cloth_entity_position;
            m_cloth_stepped_rotation = m_cloth_entity_rotation;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                ClothParticle& p = m_cloth_particles[i];
                if (m_cloth_weld_map[i] == i && p.pinned)
                {
                    p.previous_position = p.position;
                    p.position          = m_cloth_entity_position + m_cloth_entity_rotation * (p.rest_local * m_cloth_pin_scale);
                }
            }
        }

        // verlet integration
        for (ClothParticle& p : m_cloth_particles)
        {
            if (p.inverse_mass == 0.0f)
            {
                continue;
            }

            Vector3 velocity    = (p.position - p.previous_position) * damping;
            p.previous_position = p.position;
            p.position         += velocity + gravity_step;
        }

        // the point the player holds is carried toward the cursor, the weave follows it through the constraints and keeps
        // the velocity it had when it is let go, so a cloth can be thrown
        if (m_cloth_grab_index < m_cloth_particles.size())
        {
            ClothParticle& held    = m_cloth_particles[m_cloth_grab_index];
            held.previous_position = held.position;
            Vector3 to_target      = m_cloth_grab_target - held.position;
            const float length     = to_target.Length();
            if (length > cloth_grab_max_step)
            {
                to_target *= cloth_grab_max_step / length;
            }
            held.position += to_target;
        }

        // aerodynamics, every triangle is pushed along its normal by the air flowing through it, in proportion to
        // its area, which is what makes a flag ripple and snap, a sheet billow and a falling cloth float down
        {
            const float inverse_dt = 1.0f / dt;
            const float scale      = 0.25f * cloth_air_density * dt * dt / 3.0f; // half rho, half the cross product, split over 3 vertices
            for (size_t i = 0; i + 2 < m_cloth_canonical_triangles.size(); i += 3)
            {
                ClothParticle& a = m_cloth_particles[m_cloth_canonical_triangles[i]];
                ClothParticle& b = m_cloth_particles[m_cloth_canonical_triangles[i + 1]];
                ClothParticle& c = m_cloth_particles[m_cloth_canonical_triangles[i + 2]];
                if (a.inverse_mass + b.inverse_mass + c.inverse_mass == 0.0f)
                {
                    continue;
                }

                Vector3 cross      = Vector3::Cross(b.position - a.position, c.position - a.position);
                float double_area  = cross.Length();
                if (double_area < 1e-8f)
                {
                    continue;
                }
                Vector3 normal = cross / double_area;

                Vector3 velocity = ((a.position - a.previous_position) + (b.position - b.previous_position) + (c.position - c.previous_position)) * (inverse_dt / 3.0f);
                Vector3 air      = (a.wind + b.wind + c.wind) / 3.0f - velocity;
                float air_speed  = air.Length();
                if (air_speed > cloth_max_air_speed)
                {
                    air       *= cloth_max_air_speed / air_speed;
                    air_speed  = cloth_max_air_speed;
                }

                Vector3 impulse = normal * (Vector3::Dot(normal, air) * air_speed * double_area * scale);
                a.position += impulse * a.inverse_mass;
                b.position += impulse * b.inverse_mass;
                c.position += impulse * c.inverse_mass;
            }
        }

        // constraint projection, stretch keeps the weave together, bending resists folding across each edge
        auto solve = [this](const vector<ClothConstraint>& constraints, float stiffness)
        {
            for (const ClothConstraint& c : constraints)
            {
                ClothParticle& pa = m_cloth_particles[c.index_a];
                ClothParticle& pb = m_cloth_particles[c.index_b];

                float total_weight = pa.inverse_mass + pb.inverse_mass;
                if (total_weight == 0.0f)
                {
                    continue;
                }

                Vector3 delta        = pb.position - pa.position;
                float current_length = delta.Length();
                if (current_length < 1e-7f)
                {
                    continue;
                }

                Vector3 correction = delta * ((current_length - c.rest_length) / current_length * stiffness / total_weight);
                pa.position += correction * pa.inverse_mass;
                pb.position -= correction * pb.inverse_mass;
            }
        };

        // each particle is a small sphere pushed all the way out of every shape it sinks into, so cloth never ends up inside
        // a body however heavy, a simulated body takes the momentum the particle gained back once the step is done, friction
        // works on the motion relative to the shape so the cloth carries what lies on it and what lies on it stays there
        const PxSphereGeometry sphere(cloth_thickness);
        const float friction = clamp(m_friction, 0.0f, 1.0f);

        // a stiffer weave gets less slack, a trampoline gives a hand span under a crate, a flag barely stretches at all
        const float tether_scale = 1.02f + (1.0f - clamp(m_cloth_stiffness, 0.0f, 1.0f)) * 0.1f;
        const bool tethered      = !m_cloth_released && !m_cloth_tethers.empty();
        const Vector3 guide      = m_cloth_entity_rotation * m_cloth_pin_guide;
        const float strength     = guide.Length();
        const Vector3 guide_axis = strength > 0.0f ? guide / strength : Vector3::Zero;

        // how far a particle has used up the slack its tether allows, 0 where it rests and 1 where the pins hold it
        auto tautness = [this, tether_scale, tethered](uint32_t index)
        {
            const uint32_t t = tethered ? m_cloth_particle_tether[index] : UINT32_MAX;
            if (t == UINT32_MAX)
            {
                return 0.0f;
            }

            const ClothConstraint& tether = m_cloth_tethers[t];
            const float length            = Vector3::Distance(m_cloth_particles[index].position, m_cloth_particles[tether.index_b].position);
            const float slack             = tether.rest_length * (tether_scale - 1.0f);
            return slack > 1e-6f ? clamp((length - tether.rest_length) / slack, 0.0f, 1.0f) : 1.0f;
        };

        // against a simulated body the correction is split by weight, a slack particle is a few grams and yields, a taut one
        // is backed by the pins and the body gives way instead, so a sheet carries more the deeper it is pressed, the body's
        // proxy moves at once so every later contact in the step sees where it went
        auto collide = [&sphere, friction, &tautness](ClothParticle& p, uint32_t index, ClothCollider& collider, bool apply_friction)
        {
            const PxVec3 point(p.position.x, p.position.y, p.position.z);
            if (collider.bounded && !collider.bounds.contains(point))
            {
                return;
            }

            PxVec3 direction;
            PxF32 depth = 0.0f;
            if (collider.is_plane)
            {
                // a plane is a single dot product, and the floor is in every cloth's list
                direction = collider.plane_normal;
                depth     = cloth_thickness - (direction.dot(point) - collider.plane_distance);
                if (depth <= 0.0f)
                {
                    return;
                }
            }
            else if (!PxGeometryQuery::computePenetration(direction, depth, sphere, PxTransform(point), collider.geometry.any(), collider.pose) || depth <= 0.0f)
            {
                return;
            }

            const Vector3 normal(direction.x, direction.y, direction.z);
            float particle_share = 1.0f;
            if (collider.simulated)
            {
                // a controller only takes the cloth under its feet, it walks where the player steers, a curtain makes way
                const bool under_feet       = !collider.controller || direction.y < -0.5f;
                const float particle_weight = p.inverse_mass * (1.0f - tautness(index));
                particle_share              = under_feet ? particle_weight / (particle_weight + collider.inverse_mass) : 1.0f;
                collider.move_to(collider.offset - direction * (depth * (1.0f - particle_share)));
                collider.contact_sum += point;
                collider.contacts++;
            }
            p.position += normal * (depth * particle_share);

            if (apply_friction)
            {
                const PxVec3 body_step = collider.simulated ? collider.offset - collider.step_start : PxVec3(0.0f);
                Vector3 motion         = p.position - p.previous_position - Vector3(body_step.x, body_step.y, body_step.z);
                float normal_motion    = min(Vector3::Dot(motion, normal), 0.0f);
                Vector3 tangential     = motion - normal * Vector3::Dot(motion, normal);
                p.previous_position   += tangential * friction + normal * normal_motion;

                // the body is dragged along by the same weighted share, otherwise a ball sees a frictionless sheet and
                // creeps off the slightest slope
                if (collider.simulated)
                {
                    collider.move_to(collider.offset + PxVec3(tangential.x, tangential.y, tangential.z) * (friction * (1.0f - particle_share)));
                }
            }
        };

        // simulated bodies fall and fly along with the step, so the cloth has something moving to push against
        const PxVec3 gravity_velocity = to_px_vec3(PhysicsWorld::GetGravity()) * dt;
        for (uint32_t c = 0; c < collider_count; c++)
        {
            ClothCollider& collider = colliders[c];
            if (collider.simulated)
            {
                if (collider.gravity)
                {
                    collider.velocity += gravity_velocity;
                }
                collider.step_start = collider.offset;
                collider.move_to(collider.offset + collider.velocity * dt);
                collider.ballistic = collider.offset;
            }
        }

        // particles near a body are solved against it inside every iteration, so the tension the stretch constraints
        // build up reaches the body and the sheet can hold its weight instead of the body punching through
        static thread_local vector<pair<uint32_t, uint32_t>> body_pairs;
        body_pairs.clear();
        for (uint32_t c = 0; c < collider_count; c++)
        {
            if (!colliders[c].simulated)
            {
                continue;
            }

            PxBounds3 reach = colliders[c].bounds;
            reach.fattenFast(0.1f);
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                const ClothParticle& p = m_cloth_particles[i];
                if (p.inverse_mass > 0.0f && reach.contains(PxVec3(p.position.x, p.position.y, p.position.z)))
                {
                    body_pairs.emplace_back(i, c);
                }
            }
        }

        // bending is soft, one pass with the stiffness that the iterations would have compounded to costs a fraction,
        // it goes first so the stretch iterations after it smooth out the kinks a stiff bend pass leaves in the weave
        if (m_cloth_bending > 0.0f)
        {
            const float bending = 1.0f - powf(1.0f - min(m_cloth_bending, 1.0f), static_cast<float>(iterations));
            solve(m_cloth_bend_constraints, bending);
        }

        for (uint32_t iteration = 0; iteration < iterations; iteration++)
        {
            solve(m_cloth_constraints, m_cloth_stiffness);
            if (tethered)
            {
                for (const ClothConstraint& tether : m_cloth_tethers)
                {
                    // the point the player holds is tethered too, a pinned cloth cannot be pulled further than it reaches
                    ClothParticle& p      = m_cloth_particles[tether.index_a];
                    const Vector3& anchor = m_cloth_particles[tether.index_b].position;
                    if (strength > 0.0f && p.inverse_mass > 0.0f)
                    {
                        p.position += guide * Vector3::Dot(anchor - p.position, guide_axis);
                    }
                    const Vector3 delta   = p.position - anchor;
                    const float length    = delta.Length();
                    const float limit     = tether.rest_length * tether_scale;
                    if (length > limit)
                    {
                        p.position = anchor + delta * (limit / length);
                    }
                }
            }
            for (const auto& [particle, collider] : body_pairs)
            {
                collide(m_cloth_particles[particle], particle, colliders[collider], false);
            }
        }

        // final contact pass against everything, with friction
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            ClothParticle& p = m_cloth_particles[i];
            if (p.inverse_mass == 0.0f)
            {
                continue;
            }

            for (uint32_t c = 0; c < collider_count; c++)
            {
                collide(p, i, colliders[c], true);
            }
        }

        // welded duplicates follow their canonical vertex
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            uint32_t canonical = m_cloth_weld_map[i];
            if (canonical != i)
            {
                m_cloth_particles[i].position          = m_cloth_particles[canonical].position;
                m_cloth_particles[i].previous_position = m_cloth_particles[canonical].previous_position;
            }
        }

        if (m_cloth_settling)
        {
            float fastest = 0.0f;
            for (const ClothParticle& p : m_cloth_particles)
            {
                fastest = max(fastest, Vector3::DistanceSquared(p.position, p.previous_position));
            }

            const float still_step = cloth_still_speed * dt;
            m_cloth_still_time     = fastest < still_step * still_step ? m_cloth_still_time + dt : 0.0f;
            m_cloth_settle_time   += dt;
        }
    }

    void Physics::ReleaseCloth()
    {
        if (m_cloth_particles.empty() || m_cloth_released)
        {
            return;
        }

        const float inverse_mass = static_cast<float>(max(m_cloth_canonical_count, 1u)) / max(m_mass, 0.001f);
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            if (m_cloth_weld_map[i] == i && m_cloth_particles[i].pinned)
            {
                m_cloth_particles[i].inverse_mass = inverse_mass;
            }
        }
        m_cloth_released = true;
    }

    void Physics::SetClothSleeping(bool sleeping)
    {
        m_cloth_settling = false;
        if (m_cloth_sleeping == sleeping)
        {
            return;
        }

        m_cloth_sleeping = sleeping;

        // a cloth that settled wakes up from the pose it hangs in, unless its entity was moved in the meantime
        if (!sleeping && m_cloth_stepped_position == GetEntity()->GetPosition() && m_cloth_stepped_rotation == GetEntity()->GetRotation())
        {
            for (ClothParticle& p : m_cloth_particles)
            {
                p.previous_position = p.position;
            }
            return;
        }

        ResetCloth();
    }

    void Physics::SettleCloth()
    {
        if (m_cloth_particles.empty() || m_cloth_sleeping || m_cloth_settling)
        {
            return;
        }

        m_cloth_settling    = true;
        m_cloth_settle_time = 0.0f;
        m_cloth_still_time  = 0.0f;
    }

    void Physics::ResetCloth()
    {
        if (m_cloth_particles.empty())
        {
            return;
        }

        m_cloth_entity_position     = GetEntity()->GetPosition();
        m_cloth_entity_rotation     = GetEntity()->GetRotation();
        m_cloth_stepped_position    = m_cloth_entity_position;
        m_cloth_stepped_rotation    = m_cloth_entity_rotation;
        const float inverse_mass    = static_cast<float>(max(m_cloth_canonical_count, 1u)) / max(m_mass, 0.001f);
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            ClothParticle& p    = m_cloth_particles[i];
            const Vector3 local = p.pinned ? p.rest_local * m_cloth_pin_scale : p.rest_local;
            p.position          = m_cloth_entity_position + m_cloth_entity_rotation * local;
            p.previous_position = p.position;
            p.inverse_mass      = (m_cloth_weld_map[i] == i && !p.pinned) ? inverse_mass : 0.0f;
        }
        m_cloth_released   = false;
        m_cloth_stepped    = false;
        m_cloth_settling   = false;
        m_cloth_grab_index = UINT32_MAX;
        UploadCloth();
    }

    Physics* Physics::RaycastCloth(const Vector3& origin, const Vector3& direction, float max_distance, float& distance, Vector3& hit_position)
    {
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        Physics* closest = nullptr;
        distance         = max_distance;
        for (Physics* cloth : cloth_registry::cloths)
        {
            if (!cloth->m_cloth_was_playing)
            {
                continue;
            }

            const vector<ClothParticle>& particles = cloth->m_cloth_particles;
            const vector<uint32_t>& triangles      = cloth->m_cloth_canonical_triangles;
            for (size_t i = 0; i + 2 < triangles.size(); i += 3)
            {
                const float t = ray_triangle(origin, direction, particles[triangles[i]].position, particles[triangles[i + 1]].position, particles[triangles[i + 2]].position);
                if (t > 0.0f && t < distance)
                {
                    distance = t;
                    closest  = cloth;
                }
            }
        }

        if (closest)
        {
            hit_position = origin + direction * distance;
        }
        return closest;
    }

    bool Physics::IsCloth(const Physics* physics)
    {
        lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
        return find(cloth_registry::cloths.begin(), cloth_registry::cloths.end(), physics) != cloth_registry::cloths.end();
    }

    void Physics::GrabCloth(const Vector3& position)
    {
        ReleaseClothGrab();

        // the free particle nearest to where the ray hit, pins stay pinned
        uint32_t closest       = UINT32_MAX;
        float closest_distance = FLT_MAX;
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            const ClothParticle& p = m_cloth_particles[i];
            if (m_cloth_weld_map[i] != i || p.inverse_mass == 0.0f)
            {
                continue;
            }

            const float distance = Vector3::DistanceSquared(p.position, position);
            if (distance < closest_distance)
            {
                closest_distance = distance;
                closest          = i;
            }
        }

        if (closest == UINT32_MAX)
        {
            return;
        }

        ClothParticle& held       = m_cloth_particles[closest];
        m_cloth_grab_index        = closest;
        m_cloth_grab_inverse_mass = held.inverse_mass;
        m_cloth_grab_target       = held.position;
        held.inverse_mass         = 0.0f;
    }

    void Physics::ReleaseClothGrab()
    {
        if (m_cloth_grab_index < m_cloth_particles.size())
        {
            m_cloth_particles[m_cloth_grab_index].inverse_mass = m_cloth_grab_inverse_mass;
        }
        m_cloth_grab_index = UINT32_MAX;
    }

    void Physics::UploadCloth()
    {
        // write updated positions back to render vertices and recalculate normals
        if (m_cloth_base_vertices.empty())
        {
            return;
        }

        // copy cached vertices to preserve tex/tan attributes
        vector<RHI_Vertex_PosTexNorTan> updated_vertices = m_cloth_base_vertices;

        // convert world-space particles back to local space using the exact pose the physics thread pinned to
        // (avoids a 1-frame detachment gap on fast-moving attachments like vehicle whip flags while preserving live render bounds)
        Vector3 entity_pos     = GetEntity()->GetPosition();
        Quaternion entity_rot  = GetEntity()->GetRotation();
        Vector3 ref_pos        = m_cloth_released ? entity_pos : m_cloth_stepped_position;
        Quaternion ref_rot     = m_cloth_released ? entity_rot : m_cloth_stepped_rotation;
        Quaternion inv_ref_rot = ref_rot.Conjugate();
        Vector3 entity_scale   = GetEntity()->GetScale();
        Vector3 inv_scale(
            entity_scale.x != 0.0f ? 1.0f / entity_scale.x : 0.0f,
            entity_scale.y != 0.0f ? 1.0f / entity_scale.y : 0.0f,
            entity_scale.z != 0.0f ? 1.0f / entity_scale.z : 0.0f
        );

        // copy particle positions into vertex buffer (convert back to local space)
        for (uint32_t i = 0; i < m_cloth_vertex_count && i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
        {
            Vector3 local_pos = inv_ref_rot * (m_cloth_particles[i].position - ref_pos);
            local_pos.x *= inv_scale.x;
            local_pos.y *= inv_scale.y;
            local_pos.z *= inv_scale.z;

            updated_vertices[i].pos[0] = local_pos.x;
            updated_vertices[i].pos[1] = local_pos.y;
            updated_vertices[i].pos[2] = local_pos.z;
        }

        // recalculate normals from triangle faces, accumulated in float buffers and packed at the end
        vector<Vector3> tmp_normals(updated_vertices.size(), Vector3::Zero);
        vector<Vector3> tmp_tangents(updated_vertices.size(), Vector3::Zero);

        for (size_t i = 0; i + 2 < m_cloth_indices.size(); i += 3)
        {
            uint32_t i0 = m_cloth_indices[i];
            uint32_t i1 = m_cloth_indices[i + 1];
            uint32_t i2 = m_cloth_indices[i + 2];

            if (i0 >= m_cloth_vertex_count || i1 >= m_cloth_vertex_count || i2 >= m_cloth_vertex_count)
            {
                continue;
            }

            Vector3 v0(updated_vertices[i0].pos[0], updated_vertices[i0].pos[1], updated_vertices[i0].pos[2]);
            Vector3 v1(updated_vertices[i1].pos[0], updated_vertices[i1].pos[1], updated_vertices[i1].pos[2]);
            Vector3 v2(updated_vertices[i2].pos[0], updated_vertices[i2].pos[1], updated_vertices[i2].pos[2]);

            Vector3 edge1  = v1 - v0;
            Vector3 edge2  = v2 - v0;
            Vector3 normal = Vector3::Cross(edge1, edge2);

            tmp_normals[i0] += normal;
            tmp_normals[i1] += normal;
            tmp_normals[i2] += normal;
        }

        // recalculate tangents from triangle uvs and deformed positions
        for (size_t i = 0; i + 2 < m_cloth_indices.size(); i += 3)
        {
            uint32_t i0 = m_cloth_indices[i];
            uint32_t i1 = m_cloth_indices[i + 1];
            uint32_t i2 = m_cloth_indices[i + 2];

            if (i0 >= m_cloth_vertex_count || i1 >= m_cloth_vertex_count || i2 >= m_cloth_vertex_count)
            {
                continue;
            }

            Vector3 p0(updated_vertices[i0].pos[0], updated_vertices[i0].pos[1], updated_vertices[i0].pos[2]);
            Vector3 p1(updated_vertices[i1].pos[0], updated_vertices[i1].pos[1], updated_vertices[i1].pos[2]);
            Vector3 p2(updated_vertices[i2].pos[0], updated_vertices[i2].pos[1], updated_vertices[i2].pos[2]);

            Vector3 edge1 = p1 - p0;
            Vector3 edge2 = p2 - p0;

            Vector2 uv0 = updated_vertices[i0].get_uv();
            Vector2 uv1 = updated_vertices[i1].get_uv();
            Vector2 uv2 = updated_vertices[i2].get_uv();
            float du1 = uv1.x - uv0.x;
            float dv1 = uv1.y - uv0.y;
            float du2 = uv2.x - uv0.x;
            float dv2 = uv2.y - uv0.y;

            float denom = du1 * dv2 - du2 * dv1;
            if (fabsf(denom) < 1e-7f)
            {
                continue;
            }

            float inv_denom = 1.0f / denom;
            Vector3 tangent = (edge1 * dv2 - edge2 * dv1) * inv_denom;

            tmp_tangents[i0] += tangent;
            tmp_tangents[i1] += tangent;
            tmp_tangents[i2] += tangent;
        }

        // normalize and orthogonalize, pack into the vertex
        for (uint32_t i = 0; i < m_cloth_vertex_count; i++)
        {
            Vector3 n = tmp_normals[i];
            float n_len = n.Length();
            if (n_len > 1e-7f)
            {
                n /= n_len;
                updated_vertices[i].set_normal(n);
            }
            else
            {
                n = updated_vertices[i].get_normal();
            }

            Vector3 t = tmp_tangents[i];
            t = t - n * Vector3::Dot(n, t);
            float t_len = t.Length();
            if (t_len > 1e-7f)
            {
                t /= t_len;
                updated_vertices[i].set_tangent(t);
            }
        }

        // push to gpu, the mesh refits its lod bounds and meshlet spheres around the deformed shape and drops the normal
        // cones, culling against the flat rest shape would clip whatever folds or falls outside it at the screen edges
        if (!m_cloth_mesh || !m_cloth_mesh->UpdateVertices(updated_vertices, false))
        {
            GeometryBuffer::UpdateVertices(updated_vertices.data(), m_cloth_global_vertex_offset, m_cloth_vertex_count);
        }

        if (Render* render = GetEntity()->GetComponent<Render>())
        {
            // the entity box follows the rendered cloth positions so culling and blas bounds track fast-moving attachments
            BoundingBox world_box;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_cloth_particles.size()); i++)
            {
                if (m_cloth_weld_map[i] == i)
                {
                    const Vector3 position = m_cloth_released
                        ? m_cloth_particles[i].position
                        : entity_pos + entity_rot * (inv_ref_rot * (m_cloth_particles[i].position - ref_pos));
                    world_box.Merge(BoundingBox(position - Vector3(cloth_thickness), position + Vector3(cloth_thickness)));
                }
            }
            render->SetBoundingBoxOverride(world_box);

            // signal that the blas needs an in-place refit so ray-traced shadows track the deformed mesh
            render->SetNeedsBlasRefit(true);
        }
    }
    namespace { Physics::BodyFactory custom_body_factory = nullptr; }

    void Physics::SetBodyFactory(BodyFactory factory) { custom_body_factory = factory; }

    PhysicsBody& Physics::EnsureCustomBody() const
    {
        SP_ASSERT_MSG(custom_body_factory, "This world requires an application physics body factory");
        if (!m_custom_body) m_custom_body = custom_body_factory(*const_cast<Physics*>(this));
        SP_ASSERT(m_custom_body);
        return *m_custom_body;
    }
    PhysicsSettings Physics::GetSettings() const
    {
        PhysicsSettings settings;
        settings.mass = m_mass;
        settings.friction = m_friction;
        settings.friction_rolling = m_friction_rolling;
        settings.restitution = m_restitution;
        settings.is_static = m_is_static;
        settings.is_kinematic = m_is_kinematic;
        settings.position_lock = m_position_lock;
        settings.rotation_lock = m_rotation_lock;
        settings.center_of_mass = m_center_of_mass;
        settings.use_convex_hull = m_use_convex_hull;
        settings.distance_streaming = m_distance_streaming;
        settings.body_type = m_body_type;
        settings.cloth_stiffness = m_cloth_stiffness;
        settings.cloth_damping = m_cloth_damping;
        settings.cloth_bending = m_cloth_bending;
        settings.cloth_iterations = m_cloth_iterations;
        settings.cloth_wind_enabled = m_cloth_wind_enabled;
        settings.cloth_pin_direction = m_cloth_pin_direction;
        settings.cloth_pin_mode = m_cloth_pin_mode;
        return settings;
    }

    void Physics::ApplySettings(const PhysicsSettings& value)
    {
        PhysicsSettings settings = value;
        settings.Validate();
        m_mass = settings.mass;
        m_friction = settings.friction;
        m_friction_rolling = settings.friction_rolling;
        m_restitution = settings.restitution;
        if (m_body_type == BodyType::Controller || settings.body_type == BodyType::Controller)
            World::InvalidateNonRenderEntityViews(GetEntity());
        else
            World::InvalidatePhysicsViews(GetEntity());
        m_is_static = settings.is_static;
        m_is_kinematic = settings.is_kinematic;
        m_position_lock = settings.position_lock;
        m_rotation_lock = settings.rotation_lock;
        m_center_of_mass = settings.center_of_mass;
        m_use_convex_hull = settings.use_convex_hull;
        m_distance_streaming = settings.distance_streaming;
        m_body_type = settings.body_type;
        m_cloth_stiffness = settings.cloth_stiffness;
        m_cloth_damping = settings.cloth_damping;
        m_cloth_bending = settings.cloth_bending;
        m_cloth_iterations = settings.cloth_iterations;
        m_cloth_wind_enabled = settings.cloth_wind_enabled;
        m_cloth_pin_direction = settings.cloth_pin_direction;
        m_cloth_pin_mode = settings.cloth_pin_mode;
        if (StreamsCollision()) World::NotifyCollisionChanged(GetEntity());
        // One deferred rebuild after all authored values have been applied.
        m_needs_creation = true;
        GetEntity()->RefreshPreTickGate();
    }

    void Physics::CopyFrom(const Component& source)
    {
        SP_ASSERT(source.GetType() == ComponentType::Physics);
        ApplySettings(static_cast<const Physics&>(source).GetSettings());
    }
    void PhysicsSettings::Validate()
    {
        mass = isfinite(mass) ? clamp(mass, 0.001f, 10000.0f) : 1.0f;
        friction = isfinite(friction) ? max(friction, 0.0f) : 0.4f;
        friction_rolling = isfinite(friction_rolling) ? max(friction_rolling, 0.0f) : 0.4f;
        restitution = isfinite(restitution) ? clamp(restitution, 0.0f, 1.0f) : 0.2f;
        if (body_type < BodyType::Box || body_type > BodyType::Max) body_type = BodyType::Max;
        cloth_stiffness = isfinite(cloth_stiffness) ? clamp(cloth_stiffness, 0.0f, 1.0f) : 0.9f;
        cloth_damping = isfinite(cloth_damping) ? clamp(cloth_damping, 0.0f, 1.0f) : 0.01f;
        cloth_bending = isfinite(cloth_bending) ? clamp(cloth_bending, 0.0f, 1.0f) : 0.3f;
        cloth_iterations = clamp(cloth_iterations, 1u, 32u);
        if (cloth_pin_mode >= ClothPinMode::Max) cloth_pin_mode = ClothPinMode::Edge;
        cloth_pin_direction = cloth_pin_direction.IsFinite() && cloth_pin_direction.LengthSquared() > 0.0001f ? cloth_pin_direction.Normalized() : Vector3::Up;
    }
    void Physics::SetClothStiffness(float stiffness)
    {
        PhysicsSettings settings = GetSettings();
        settings.cloth_stiffness = stiffness;
        settings.Validate();
        m_cloth_stiffness = settings.cloth_stiffness;
    }
    void Physics::SetClothDamping(float damping)
    {
        PhysicsSettings settings = GetSettings();
        settings.cloth_damping = damping;
        settings.Validate();
        m_cloth_damping = settings.cloth_damping;
    }
    void Physics::SetClothBending(float bending)
    {
        PhysicsSettings settings = GetSettings();
        settings.cloth_bending = bending;
        settings.Validate();
        m_cloth_bending = settings.cloth_bending;
    }
    void Physics::SetClothIterations(uint32_t count)
    {
        PhysicsSettings settings = GetSettings();
        settings.cloth_iterations = count;
        settings.Validate();
        m_cloth_iterations = settings.cloth_iterations;
    }
}
