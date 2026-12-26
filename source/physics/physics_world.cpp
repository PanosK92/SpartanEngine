/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= includes ==========================
#include "pch.h"
#include "../error_handling/crash_handler.h"
#include "physics_world.h"
#include "../core/thread_pool.h"
#include "progress_tracker.h"
#include "../profiling/profiler.h"
#include "../rendering/renderer.h"
#include "../input/input.h"
#include "../world/entity.h"
#include "../world/components/camera.h"
#include "../world/components/physics.h"
#include "../world/components/ragdoll.h"
#include "../world/world.h"
#include "../car/car.h"
#include "../commands/console/console_commands.h"
#include <thread>
#include <chrono>
#include <condition_variable>
SP_WARNINGS_OFF
#ifdef DEBUG
    #define _DEBUG 1
    #undef NDEBUG
#else
    #define NDEBUG 1
    #undef _DEBUG
#endif
#define PX_PHYSX_STATIC_LIB
#include <physx/PxPhysicsAPI.h>
#include "physics_scene_config.h"
#include "physics_dispatcher.h"
#include "../math/intrinsics.h"
#include "physics_scene_origin.h"
SP_WARNINGS_ON
//=====================================

//= namespaces ================
using namespace std;
using namespace spartan::math;
using namespace physx;
//=============================

namespace spartan
{
    namespace
    {
        recursive_mutex physx_mutex;
        PhysicsWorld::StepStatistics step_statistics;
        TConsoleVar<bool> cvar_physics_assist("physics.assist", true, "Execute ready PhysX jobs on the calling thread while waiting for simulation results");
        TConsoleVar<bool> cvar_physics_threaded("physics.threaded", true, "Run the fixed simulation steps on a dedicated thread, overlapped with rendering");
        PhysicsSceneOrigin scene_origin;
        using CollisionInterest = PhysicsWorld::CollisionInterest;
        vector<CollisionInterest> collision_interests;
        atomic<uint64_t> collision_interest_revision{1};
        constexpr float collision_interest_slack = 2.0f;

        // Activation runs on several world workers. They share an immutable view
        // between participant moves, without serializing every actor test on PhysX.
        const vector<CollisionInterest>& collision_interest_snapshot()
        {
            thread_local vector<CollisionInterest> snapshot;
            thread_local uint64_t revision = 0;
            if (revision != collision_interest_revision.load(memory_order_acquire))
            {
                lock_guard<recursive_mutex> lock(physx_mutex);
                snapshot = collision_interests;
                revision = collision_interest_revision.load(memory_order_relaxed);
            }
            return snapshot;
        }
    }

    void PhysicsWorld::SetCollisionInterest(const void* owner, const Vector3& position, float radius)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        for (CollisionInterest& interest : collision_interests)
        {
            if (interest.owner != owner) continue;
            const float padded_radius = max(radius, 0.0f) + collision_interest_slack;
            // Keep a fixed conservative envelope until the participant leaves
            // its slack. All points in its real radius remain inside this envelope.
            if (interest.radius == padded_radius &&
                Vector3::DistanceSquared(interest.position, position) <= collision_interest_slack * collision_interest_slack)
                return;
            interest.position = position;
            interest.radius = padded_radius;
            collision_interest_revision.fetch_add(1, memory_order_release);
            return;
        }
        collision_interests.push_back({owner, position, max(radius, 0.0f) + collision_interest_slack});
        collision_interest_revision.fetch_add(1, memory_order_release);
    }

    void PhysicsWorld::RemoveCollisionInterest(const void* owner)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        if (erase_if(collision_interests, [owner](const CollisionInterest& interest) { return interest.owner == owner; }))
            collision_interest_revision.fetch_add(1, memory_order_release);
    }

    uint64_t PhysicsWorld::GetCollisionInterestRevision()
    {
        return collision_interest_revision.load(memory_order_acquire);
    }

    const vector<PhysicsWorld::CollisionInterest>& PhysicsWorld::GetCollisionInterests()
    {
        return collision_interest_snapshot();
    }

    bool PhysicsWorld::HasCollisionInterests()
    {
        return !collision_interest_snapshot().empty();
    }

    bool PhysicsWorld::IsCollisionAreaCovered(const BoundingBox& bounds, float extra_radius)
    {
        for (const CollisionInterest& interest : collision_interest_snapshot())
        {
            const float radius = interest.radius + extra_radius;
            if (Vector3::Max((interest.position - bounds.GetMin()).Abs(), (interest.position - bounds.GetMax()).Abs()).LengthSquared() <= radius * radius)
                return true;
        }
        return false;
    }

    bool PhysicsWorld::IsCollisionRelevant(const BoundingBox& bounds, float extra_radius)
    {
        for (const CollisionInterest& interest : collision_interest_snapshot())
        {
            const float radius = interest.radius + extra_radius;
            if (Vector3::DistanceSquared(interest.position, bounds.GetClosestPoint(interest.position)) <= radius * radius)
                return true;
        }
        return false;
    }

    namespace settings
    {
        float gravity = -9.81f; // gravity value in m/s^2
        constexpr float hz = 200.0f; // simulation frequency in hz
    }
    
    namespace
    {
        struct StepCallback
        {
            const void* owner;
            std::function<void(float)> callback;
        };

        PhysicsWorld::ContactObserver contact_observer = nullptr;
        vector<StepCallback> step_callbacks;
        unordered_map<const void*, uint64_t> callback_generations;
        uint64_t callback_revision = 0;
    }

    namespace picking
    {
        static PxRigidDynamic* picked_body = nullptr;
        static PxRigidDynamic* dummy_actor = nullptr;
        static PxD6Joint* joint            = nullptr;
        static PxReal pick_distance        = 0.0f;
        static Physics* picked_cloth       = nullptr; // cloth lives outside physx, it is held by a particle instead of a joint

        void PickBody()
        {
            // get camera
            Camera* camera = World::GetCamera();
            if (!camera)
            {
                return;
            }

            // get picking ray
            Ray picking_ray = camera->ComputeRay(Input::GetMousePositionRelativeToEditorViewport());
            const Vector3 local_start = PhysicsWorld::ToPhysicsPosition(picking_ray.GetStart());
            PxVec3 origin(local_start.x, local_start.y, local_start.z);
            PxVec3 direction(picking_ray.GetDirection().x, picking_ray.GetDirection().y, picking_ray.GetDirection().z);

            // normalize direction
            direction.normalize();

            // raycast
            PxRaycastBuffer hit;
            PxQueryFilterData filter_data(PxQueryFlag::eDYNAMIC); // only pick dynamic bodies - static/kinematic can be moved as per usual from the editor
            PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            const bool hit_body = scene->raycast(origin, direction, 1000.0f, hit, PxHitFlag::eDEFAULT, filter_data) && hit.hasBlock;

            // cloth is tested against its own triangles, it is grabbed at the point the ray hits when nothing simulated is in front of it
            float cloth_distance = 0.0f;
            Vector3 cloth_hit    = Vector3::Zero;
            if (Physics* cloth = Physics::RaycastCloth(picking_ray.GetStart(), Vector3(direction.x, direction.y, direction.z), 1000.0f, cloth_distance, cloth_hit))
            {
                if (!hit_body || cloth_distance < hit.block.distance)
                {
                    picked_cloth  = cloth;
                    pick_distance = cloth_distance;
                    cloth->GrabCloth(cloth_hit);
                    return;
                }
            }

            if (hit_body)
            {
                PxRigidActor* actor = hit.block.actor;
                if (PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>())
                {
                    // the car the player sits in or watches is never grabbed, a click from the seat that misses a control would yank the chassis
                    if (Car* viewed = Car::GetViewed())
                    {
                        Entity* car_root = viewed->GetRootEntity();
                        for (Entity* entity = static_cast<Entity*>(dynamic->userData); entity && car_root; entity = entity->GetParent())
                        {
                            if (entity == car_root)
                            {
                                return;
                            }
                        }
                    }

                    // frozen ragdoll limbs are kinematic, wake them so the pick joint can drag
                    if (Entity* entity = static_cast<Entity*>(dynamic->userData))
                    {
                        if (Ragdoll* ragdoll = entity->GetComponent<Ragdoll>())
                        {
                            if (ragdoll->IsFrozen())
                            {
                                const Vector3 wake_pos(
                                    hit.block.position.x,
                                    hit.block.position.y,
                                    hit.block.position.z
                                );
                                if (!ragdoll->Wake(PhysicsWorld::ToWorldPosition(wake_pos), Vector3::Zero))
                                {
                                    return;
                                }
                            }

                            // drop kick velocity so grab does not fling him upward
                            if (ragdoll->IsDead())
                            {
                                ragdoll->PrepareForPick();
                            }
                        }
                    }

                    // store the picked body
                    picked_body = dynamic;

                    // compute hit point in world space
                    PxVec3 hit_pos = hit.block.position;

                    // create dummy kinematic actor at hit point
                    PxTransform dummy_transform(hit_pos);
                    PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
                    dummy_actor = physics->createRigidDynamic(dummy_transform);
                    dummy_actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);
                    scene->addActor(*dummy_actor);

                    // kill motion on the grabbed limb itself before the spring attaches
                    picked_body->setLinearVelocity(PxVec3(0.0f, 0.0f, 0.0f));
                    picked_body->setAngularVelocity(PxVec3(0.0f, 0.0f, 0.0f));
                    picked_body->clearForce();
                    picked_body->clearTorque();

                    // create d6 joint between dummy and picked body
                    PxTransform local_frame_body = PxTransform(picked_body->getGlobalPose().transformInv(hit_pos));
                    joint = PxD6JointCreate(*physics, dummy_actor, PxTransform(PxIdentity), picked_body, local_frame_body);

                    // configure joint as a spring-like constraint
                    joint->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
                    joint->setMotion(PxD6Axis::eY, PxD6Motion::eFREE);
                    joint->setMotion(PxD6Axis::eZ, PxD6Motion::eFREE);
                    joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLOCKED);
                    joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
                    joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);

                    // stiff + heavily damped so the grab snaps to the mouse without bouncing
                    const float stiffness = 2500.0f;
                    const float damping   = 500.0f;
                    joint->setDrive(PxD6Drive::eX, PxD6JointDrive(stiffness, damping, PX_MAX_F32, true));
                    joint->setDrive(PxD6Drive::eY, PxD6JointDrive(stiffness, damping, PX_MAX_F32, true));
                    joint->setDrive(PxD6Drive::eZ, PxD6JointDrive(stiffness, damping, PX_MAX_F32, true));

                    // store initial distance along the ray
                    pick_distance = (hit_pos - origin).magnitude();
                }
            }
        }

        void UnpickBody()
        {
            if (picked_cloth)
            {
                if (Physics::IsCloth(picked_cloth))
                {
                    picked_cloth->ReleaseClothGrab();
                }
                picked_cloth = nullptr;
            }

            if (picked_body && joint)
            {
                lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
                joint->release();
                joint = nullptr;

                PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
                scene->removeActor(*dummy_actor);
                dummy_actor->release();
                dummy_actor = nullptr;

                picked_body = nullptr;
            }
        }

        void MovePickedBody()
        {
            if (picked_cloth)
            {
                Camera* camera = World::GetCamera();
                if (!camera || !Physics::IsCloth(picked_cloth))
                {
                    picked_cloth = nullptr;
                    return;
                }

                const Ray picking_ray = camera->ComputeRay(Input::GetMousePositionRelativeToEditorViewport());
                picked_cloth->MoveClothGrab(picking_ray.GetStart() + picking_ray.GetDirection().Normalized() * pick_distance);
                return;
            }

            if (!picked_body || !dummy_actor || !joint)
            {
                return;
            }

            Camera* camera = World::GetCamera();
            if (!camera)
            {
                return;
            }

            Ray picking_ray = camera->ComputeRay(Input::GetMousePositionRelativeToEditorViewport());
            const Vector3 local_start = PhysicsWorld::ToPhysicsPosition(picking_ray.GetStart());
            PxVec3 origin(local_start.x, local_start.y, local_start.z);
            PxVec3 direction(picking_ray.GetDirection().x, picking_ray.GetDirection().y, picking_ray.GetDirection().z);

            // normalize direction
            direction.normalize();

            // compute target position along the ray
            PxVec3 target = origin + direction * pick_distance;

            // move dummy actor to target
            lock_guard<recursive_mutex> lock(PhysicsWorld::GetMutex());
            dummy_actor->setKinematicTarget(PxTransform(target));
        }
    }

    class PhysXLogging : public physx::PxErrorCallback
    {
    public:
        void reportError(physx::PxErrorCode::Enum code, const char* message, const char* file, int line) override
        {
            string error_message = string(message) + " (File: " + file + ", Line: " + to_string(line) + ")";
            switch (code)
            {
                case physx::PxErrorCode::eINVALID_PARAMETER: SP_LOG_ERROR("PhysX Invalid Parameter: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eINVALID_OPERATION: SP_LOG_ERROR("PhysX Invalid Operation: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eOUT_OF_MEMORY: SP_LOG_ERROR("PhysX Out of Memory: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eDEBUG_INFO: SP_LOG_INFO("PhysX Debug Info: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eDEBUG_WARNING: SP_LOG_WARNING("PhysX Debug Warning: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eINTERNAL_ERROR: SP_LOG_ERROR("PhysX Internal Error: %s", error_message.c_str()); break;
                case physx::PxErrorCode::eABORT: SP_LOG_ERROR("PhysX Abort: %s", error_message.c_str()); break;
                case physx::PxErrorCode::ePERF_WARNING: SP_LOG_WARNING("PhysX Perf Warning: %s", error_message.c_str()); break;
                default: SP_LOG_ERROR("PhysX Unknown Error (%d): %s", code, error_message.c_str()); break;
            }
        }
    };

    namespace
    {
        static PxDefaultAllocator allocator;
        static PhysXLogging logger;
        static PxFoundation* foundation           = nullptr;
        static PxPhysics* physics                 = nullptr;
        static PxScene* scene                     = nullptr;
        static PhysicsDispatcher* dispatcher = nullptr;
        static mutex contact_mutex;
        static vector<PhysicsContact> pending_contacts;

        void queue_contact(Entity* entity_a, Entity* entity_b, const Vector3& position, const Vector3& normal, const Vector3& impulse,
            const Vector3& relative_velocity = Vector3::Zero, uint32_t tracked_actor_mask = 0,
            const Vector3& local_a = Vector3::Zero, const Vector3& local_b = Vector3::Zero)
        {
            if ((!entity_a || !entity_b) && !tracked_actor_mask)
            {
                return;
            }

            PhysicsContact contact;
            contact.entity_a = entity_a;
            contact.entity_b = entity_b;
            contact.position = position;
            contact.normal = normal;
            contact.impulse = impulse;
            contact.relative_velocity = relative_velocity;
            contact.tracked_actor_mask = tracked_actor_mask;
            contact.actor_local_position[0] = local_a;
            contact.actor_local_position[1] = local_b;

            lock_guard<mutex> lock(contact_mutex);
            pending_contacts.push_back(contact);
        }

        class ContactReportCallback : public PxSimulationEventCallback
        {
        public:
            void onConstraintBreak(PxConstraintInfo*, PxU32) override {}
            void onWake(PxActor**, PxU32) override {}
            void onSleep(PxActor**, PxU32) override {}
            void onAdvance(const PxRigidBody* const*, const PxTransform*, const PxU32) override {}

            void onContact(const PxContactPairHeader& pair_header, const PxContactPair* pairs, PxU32 pair_count) override
            {
                if (pair_header.flags & (PxContactPairHeaderFlag::eREMOVED_ACTOR_0 | PxContactPairHeaderFlag::eREMOVED_ACTOR_1))
                {
                    return;
                }

                Entity* entity_a = pair_header.actors[0]
                    ? static_cast<Entity*>(pair_header.actors[0]->userData)
                    : nullptr;
                Entity* entity_b = pair_header.actors[1]
                    ? static_cast<Entity*>(pair_header.actors[1]->userData)
                    : nullptr;
                const uint32_t tracked_mask = contact_observer ? contact_observer(pair_header, pairs, pair_count) : 0;
                if ((!entity_a || !entity_b) && !tracked_mask) return;

                for (PxU32 i = 0; i < pair_count; ++i)
                {
                    const PxContactPair& pair = pairs[i];
                    // found + persists: a fast car can stay overlapping after a weak first touch
                    const PxPairFlags touch_events =
                        PxPairFlag::eNOTIFY_TOUCH_FOUND | PxPairFlag::eNOTIFY_TOUCH_PERSISTS | PxPairFlag::eNOTIFY_TOUCH_CCD;
                    if (!(pair.events & touch_events))
                    {
                        continue;
                    }

                    Vector3 position = Vector3::Zero;
                    Vector3 normal = Vector3::Up;
                    Vector3 impulse = Vector3::Zero;
                    PxContactPairPoint points[4];
                    const PxU32 point_count = pair.extractContacts(points, 4);
                    if (point_count > 0)
                    {
                        // Use an actual loaded point rather than a possibly unloaded manifold corner.
                        for (PxU32 point = 1; point < point_count; ++point)
                            if (points[point].impulse.magnitudeSquared() > points[0].impulse.magnitudeSquared())
                                std::swap(points[0], points[point]);
                        // fetchResults can dispatch this callback on a worker
                        // while the caller holds physx_mutex. The origin is
                        // immutable for the whole simulate/fetch interval.
                        const PxVec3 world = points[0].position + scene_origin.offset;
                        position = Vector3(world.x, world.y, world.z);
                        normal = Vector3(points[0].normal.x, points[0].normal.y, points[0].normal.z);
                        impulse = Vector3(points[0].impulse.x, points[0].impulse.y, points[0].impulse.z);
                    }

                    Vector3 relative_velocity = Vector3::Zero;
                    Vector3 local_position[2] = {};
                    if (point_count > 0 && pair_header.extraDataStreamSize)
                    {
                        const PxContactPairVelocity* velocity = nullptr;
                        const PxContactPairPose* pose = nullptr;
                        PxContactPairExtraDataIterator extra(pair_header.extraDataStream, pair_header.extraDataStreamSize);
                        while (extra.nextItemSet() && extra.contactPairIndex <= i)
                        {
                            if (extra.contactPairIndex == i)
                            {
                                if (extra.preSolverVelocity) velocity = extra.preSolverVelocity;
                                if (extra.eventPose)         pose     = extra.eventPose;
                            }
                        }
                        if (velocity && pose)
                        {
                            PxVec3 v[2];
                            for (uint32_t actor = 0; actor < 2; ++actor)
                            {
                                const PxVec3 local = pose->globalPose[actor].transformInv(points[0].position);
                                local_position[actor] = Vector3(local.x, local.y, local.z);
                                PxTransform center = pose->globalPose[actor];
                                if (auto* body = pair_header.actors[actor]->is<PxRigidBody>()) center *= body->getCMassLocalPose();
                                v[actor] = velocity->linearVelocity[actor] + velocity->angularVelocity[actor].cross(points[0].position - center.p);
                            }
                            const PxVec3 relative = v[0] - v[1];
                            relative_velocity = Vector3(relative.x, relative.y, relative.z);
                        }
                    }
                    // CCD subpasses can omit extraDataStream preSolverVelocity; fall back to actor velocities immediately
                    if (relative_velocity.LengthSquared() < 1.0e-5f)
                    {
                        PxVec3 v0(0.0f);
                        PxVec3 v1(0.0f);
                        if (auto* b0 = pair_header.actors[0] ? pair_header.actors[0]->is<PxRigidDynamic>() : nullptr) v0 = b0->getLinearVelocity();
                        if (auto* b1 = pair_header.actors[1] ? pair_header.actors[1]->is<PxRigidDynamic>() : nullptr) v1 = b1->getLinearVelocity();
                        const PxVec3 rel = v0 - v1;
                        relative_velocity = Vector3(rel.x, rel.y, rel.z);
                    }
                    queue_contact(entity_a, entity_b, position, normal, impulse, relative_velocity, tracked_mask, local_position[0], local_position[1]);
                }
            }

            void onTrigger(PxTriggerPair* pairs, PxU32 count) override
            {
                for (PxU32 i = 0; i < count; ++i)
                {
                    const PxTriggerPair& pair = pairs[i];
                    if (pair.status != PxPairFlag::eNOTIFY_TOUCH_FOUND)
                    {
                        continue;
                    }
                    if (pair.flags & (PxTriggerPairFlag::eREMOVED_SHAPE_TRIGGER | PxTriggerPairFlag::eREMOVED_SHAPE_OTHER))
                    {
                        continue;
                    }

                    Entity* trigger_entity = pair.triggerActor
                        ? static_cast<Entity*>(pair.triggerActor->userData)
                        : nullptr;
                    Entity* other_entity = pair.otherActor
                        ? static_cast<Entity*>(pair.otherActor->userData)
                        : nullptr;
                    queue_contact(trigger_entity, other_entity, Vector3::Zero, Vector3::Up, Vector3::Zero);
                }
            }
        };

        static ContactReportCallback contact_callback;

        PhysicsWorld::CollisionFilter collision_filter = nullptr;

        PxFilterFlags collision_filter_shader(
            PxFilterObjectAttributes attributes0, PxFilterData filter_data0,
            PxFilterObjectAttributes attributes1, PxFilterData filter_data1,
            PxPairFlags& pair_flags, const void* constant_block, PxU32 constant_block_size)
        {
            const PhysicsCollisionResponse response = collision_filter
                ? collision_filter(filter_data0.word2, filter_data0.word3, filter_data1.word2, filter_data1.word3)
                : PhysicsCollisionResponse{false, filter_data0.word2 != 0 || filter_data1.word2 != 0, false};
            if (response.suppress) return PxFilterFlag::eSUPPRESS;
            const PxFilterFlags flags = PxDefaultSimulationFilterShader(
                attributes0, filter_data0, attributes1, filter_data1, pair_flags, constant_block, constant_block_size);
            if (!PxFilterObjectIsTrigger(attributes0) && !PxFilterObjectIsTrigger(attributes1))
            {
                pair_flags |= PxPairFlag::eDETECT_CCD_CONTACT;
                if (response.report_contacts)
                    pair_flags |= PxPairFlag::eNOTIFY_TOUCH_FOUND | PxPairFlag::eNOTIFY_TOUCH_PERSISTS | PxPairFlag::eNOTIFY_CONTACT_POINTS;
                if (response.modify_static_contacts && (PxGetFilterObjectType(attributes0) == PxFilterObjectType::eRIGID_STATIC || PxGetFilterObjectType(attributes1) == PxFilterObjectType::eRIGID_STATIC))
                    pair_flags |= PxPairFlag::eMODIFY_CONTACTS;
                if (response.report_velocity)
                    pair_flags |= PxPairFlag::ePRE_SOLVER_VELOCITY | PxPairFlag::eCONTACT_EVENT_POSE | PxPairFlag::eNOTIFY_TOUCH_CCD;
            }
            return flags;
        }
    }

    namespace
    {
        // physx builds its debug render buffer inside fetchResults for every visualised shape, so these
        // stay off until something actually draws them, a terrain grid is millions of triangles and
        // generating lines for it stalls every simulation step even when nobody reads the buffer
        void set_visualization_enabled(bool enabled)
        {
            if (!scene)
            {
                return;
            }

            const float value = enabled ? 1.0f : 0.0f;
            scene->setVisualizationParameter(PxVisualizationParameter::eSCALE, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCULL_BOX, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eWORLD_AXES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eACTOR_AXES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCOLLISION_SHAPES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCOLLISION_AXES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCOLLISION_COMPOUNDS, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCOLLISION_EDGES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCONTACT_POINT, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCONTACT_NORMAL, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCONTACT_ERROR, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eCONTACT_IMPULSE, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eJOINT_LOCAL_FRAMES, value);
            scene->setVisualizationParameter(PxVisualizationParameter::eJOINT_LIMITS, value);
        }
    }

    namespace simulation_thread
    {
        // the main thread prepares a batch after World::Tick and joins it before Engine::Tick returns,
        // so the editor, mcp and world loading never touch physx while a batch is in flight
        thread worker;
        mutex batch_mutex;
        condition_variable batch_ready;
        condition_variable batch_done;
        bool in_flight       = false;
        bool exit_requested  = false;
        uint32_t step_count  = 0;
        float step_size      = 0.0f;
        uint32_t queued_steps = 0;
        float queued_step_size = 0.0f;

        double elapsed_ms(chrono::steady_clock::time_point start)
        {
            return chrono::duration<double, milli>(chrono::steady_clock::now() - start).count();
        }

        void run_steps(uint32_t count, float step)
        {
            const auto batch_start = chrono::steady_clock::now();
            double callbacks_ms    = 0.0;
            for (uint32_t step_index = 0; step_index < count; ++step_index)
            {
                lock_guard<recursive_mutex> lock(physx_mutex);

                // snapshot entries so callback registration can change during an update
                static vector<pair<StepCallback, uint64_t>> callbacks;
                static uint64_t snapshot_revision = numeric_limits<uint64_t>::max();
                if (snapshot_revision != callback_revision)
                {
                    callbacks.clear();
                    callbacks.reserve(step_callbacks.size());
                    for (const StepCallback& entry : step_callbacks)
                        callbacks.emplace_back(entry, callback_generations.at(entry.owner));
                    snapshot_revision = callback_revision;
                }
                const auto callbacks_start = chrono::steady_clock::now();
                SP_PROFILE_CPU_START("physics_step_callbacks");
                for (const auto& [entry, generation] : callbacks)
                {
                    // A callback may remove or replace another callback. Only invoke
                    // the registration captured by this step's immutable snapshot.
                    const auto current = callback_generations.find(entry.owner);
                    if (current != callback_generations.end() && current->second == generation)
                        entry.callback(step);
                }
                SP_PROFILE_CPU_END();
                callbacks_ms += elapsed_ms(callbacks_start);

                SP_PROFILE_CPU_START("physics_buoyancy");
                // buoyancy from the fft water, applied per step so the force integrates consistently
                Physics::TickBuoyancy(step);
                SP_PROFILE_CPU_END();
                Physics::TickKinematics(step_index, count);
                SP_PROFILE_CPU_START("physics_simulate");
                SP_PROFILE_CPU_START("physics_dispatch");
                scene->simulate(step);
                SP_PROFILE_CPU_END();
                // The next substep's forces/queries read these results, so steps stay serial
                SP_PROFILE_CPU_START("physics_fetch_results");
#if defined(__EMSCRIPTEN__)
                // emscripten's thread stubs return 0 from pthread_cond_timedwait, so physx's checkResults spins forever on an unset
                // sync, with no other threads an empty queue means the step is complete and its sync is set
                while (dispatcher->Assist())
                {
                    ++step_statistics.assisted_tasks;
                }
#else
                // A worker finishing a contact task normally publishes another
                // one in a few microseconds. Yielding the simulation thread at
                // every gap can cost an entire scheduling slice under load.
                uint32_t idle = 0;
                while ((cvar_physics_assist.GetValue() || dispatcher->getWorkerCount() == 0) && !scene->checkResults(false))
                {
                    if (dispatcher->Assist())
                    {
                        ++step_statistics.assisted_tasks;
                        idle = 0;
                    }
                    else if (++idle < 128)
                    {
                        _mm_pause();
                    }
                    else
                    {
                        std::this_thread::yield();
                    }
                }
#endif
                scene->fetchResults(true);
                SP_PROFILE_CPU_END();
                SP_PROFILE_CPU_END();
                PxSimulationStatistics stats;
                scene->getSimulationStatistics(stats);
                ++step_statistics.steps;
                step_statistics.simulated_seconds += step;
                step_statistics.active_bodies = max(step_statistics.active_bodies, stats.nbActiveDynamicBodies);
                step_statistics.active_constraints = max(step_statistics.active_constraints, stats.nbActiveConstraints);
                step_statistics.solver_rows = max(step_statistics.solver_rows, stats.nbAxisSolverConstraints);
                step_statistics.contact_pairs = max(step_statistics.contact_pairs, stats.nbDiscreteContactPairsWithContacts);
            }
            step_statistics.callbacks_ms  = static_cast<float>(callbacks_ms);
            step_statistics.simulation_ms = static_cast<float>(elapsed_ms(batch_start));
        }

        void worker_main()
        {
            CrashHandler::InitializeThread();
            unique_lock<mutex> lock(batch_mutex);
            while (true)
            {
                batch_ready.wait(lock, [] { return exit_requested || (in_flight && step_count > 0); });
                if (exit_requested)
                {
                    return;
                }

                const uint32_t count = step_count;
                const float step     = step_size;
                lock.unlock();
                run_steps(count, step);
                lock.lock();
                step_count = 0;
                in_flight  = false;
                batch_done.notify_all();
            }
        }

        void start()
        {
            exit_requested = false;
#if !defined(__EMSCRIPTEN__)
            worker = thread(worker_main);
#endif
        }

        void stop()
        {
            {
                lock_guard<mutex> lock(batch_mutex);
                exit_requested = true;
            }
            batch_ready.notify_all();
            if (worker.joinable())
            {
                worker.join();
            }
        }
    }

    void PhysicsWorld::Initialize()
    {
        scene_origin = PhysicsSceneOrigin();
        // foundation
        foundation = PxCreateFoundation(PX_PHYSICS_VERSION, allocator, logger);
        SP_ASSERT(foundation);

        // physics
        physics = PxCreatePhysics(PX_PHYSICS_VERSION, *foundation, PxTolerancesScale(), false, nullptr);
        SP_ASSERT(physics);

        // scene
        PxSceneDesc scene_desc(physics->getTolerancesScale());
        scene_desc.gravity                 = PxVec3(0.0f, settings::gravity, 0.0f);
        // Independent vehicle islands can solve concurrently. Keep the pool small
        // to leave CPU capacity for rendering and avoid tiny-task scheduling overhead.
#if defined(__EMSCRIPTEN__)
        // no threads in the browser, the fetch loop runs every task on the caller through Assist
        const uint32_t physics_workers = 0;
#else
        // The simulation thread also consumes work. Make independent suspension
        // assemblies eligible for separate solver tasks on larger machines.
        const uint32_t threads = thread::hardware_concurrency();
        const uint32_t physics_workers = threads >= 24 ? 4u : threads >= 16 ? 3u : 1u;
        if (physics_workers > 1)
            scene_desc.solverBatchSize = 40;
#endif
        scene_desc.cpuDispatcher           = new PhysicsDispatcher(physics_workers);
        scene_desc.filterShader            = collision_filter_shader;
        scene_desc.simulationEventCallback = &contact_callback;
        ConfigurePhysicsScene(scene_desc);
        scene                              = physics->createScene(scene_desc);
        SP_ASSERT(scene);

        // store dispatcher
        dispatcher = static_cast<PhysicsDispatcher*>(scene_desc.cpuDispatcher);

        // debug visualization parameters are enabled on demand, see DrawDebugVisualization
        set_visualization_enabled(false);

        simulation_thread::start();
    }

    void PhysicsWorld::Shutdown()
    {
        WaitForSimulation();
        simulation_thread::stop();

        // cleanup picking
        picking::UnpickBody();

        // release controller manager (owned by physics component system)
        Physics::Shutdown();
        contact_observer = nullptr;
        step_callbacks.clear();
        collision_interests.clear();
        collision_interest_revision.fetch_add(1, memory_order_release);
        callback_generations.clear();
        ++callback_revision;

        {
            lock_guard<mutex> lock(contact_mutex);
            pending_contacts.clear();
        }

        // release physx resources
        PX_RELEASE(scene);
        PX_RELEASE(dispatcher);
        PX_RELEASE(physics);
        PX_RELEASE(foundation);
    }

    const vector<PhysicsContact>& PhysicsWorld::GetFrameContacts()
    {
        return pending_contacts;
    }

    void PhysicsWorld::Tick()
    {
        SP_PROFILE_CPU();
        WaitForSimulation();
        simulation_thread::queued_steps = 0;
        static float accumulated_time = 0.0f;
        static bool starting_play = false;

        // Loading, play boot and paused/editor time are not simulation debt.
        if (ProgressTracker::IsLoading() || World::IsPlayBooting() || !Engine::IsPlayingUnpaused())
        {
            starting_play = World::IsPlayBooting();
            accumulated_time = 0.0f;
            return;
        }

        if (Engine::IsFlagSet(EngineMode::Playing))
        {
            // simulation (frozen while paused)
            {
                const float fixed_time_step   = 1.0f / settings::hz;
                // At 60 FPS this is normally three or four steps. A load, debugger
                // stop or streaming hitch must not cause an unbounded catch-up spiral.
                // The cap is 40 ms of simulation per frame, so below 25 FPS the world
                // runs in slow motion. Keep that in mind when judging vehicle behaviour.
                constexpr uint32_t max_steps_per_frame = 8;
                // slow motion keeps the real step cadence and shortens each step, stepping less often
                // would leave frames with no step at all and the world would visibly stutter
                const float time_scale = static_cast<float>(Timer::GetTimeScale());
                if (time_scale <= 0.0f)
                {
                    accumulated_time = 0.0f;
                    lock_guard<mutex> lock(contact_mutex);
                    pending_contacts.clear();
                    return;
                }
                const float step_scale = min(time_scale, 1.0f);
                // The first delta spans Play callbacks, before any simulation
                // ran. Start with one step instead of catching up editor time.
                const float elapsed = starting_play && !Timer::GetFixedDeltaSec() ? fixed_time_step :
                    max(static_cast<float>(Timer::GetDeltaTimeRealSec()), 0.0f) * max(time_scale, 1.0f);
                starting_play = false;
                accumulated_time += min(elapsed, fixed_time_step * max_steps_per_frame);

                // the steps run in Simulate, after World::Tick has applied this frame's inputs
                while (accumulated_time >= fixed_time_step)
                {
                    ++simulation_thread::queued_steps;
                    accumulated_time -= fixed_time_step;
                }
                simulation_thread::queued_step_size = fixed_time_step * step_scale;
            }
            // object picking, a physics toy behind alt so a plain click stays free for gameplay (doors, stalks, menus)
            // skip when right is held so cube shoot does not also grab, and when a script outlined what the click will use
            {
                const bool alt = Input::GetKey(KeyCode::Alt_Left) || Input::GetKey(KeyCode::Alt_Right);
                if (Input::GetKeyDown(KeyCode::Click_Left) &&
                    alt &&
                    Input::GetMouseIsInViewport() &&
                    !Input::GetKey(KeyCode::Click_Right) &&
                    !Renderer::GetGameplayHighlight())
                {
                    picking::PickBody();
                }
                else if (Input::GetKeyUp(KeyCode::Click_Left))
                {
                    picking::UnpickBody();
                }
                picking::MovePickedBody();
            }
        }

    }

    void PhysicsWorld::Simulate()
    {
        SP_PROFILE_CPU();
        WaitForSimulation();
        step_statistics = {};

        // fresh contact list for this frame's simulation steps
        {
            lock_guard<mutex> lock(contact_mutex);
            pending_contacts.clear();
        }

        // World::Tick can leave play or pause, the steps were owed to the state Tick saw
        const uint32_t count = simulation_thread::queued_steps;
        simulation_thread::queued_steps = 0;
        const bool can_step = Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading();
        if (count == 0 || !scene || !can_step)
        {
            return;
        }

        // the origin stays fixed for the whole batch, contact callbacks read it from physx workers
        if (Camera* camera = World::GetCamera())
        {
            RebaseOrigin(camera->GetEntity()->GetPosition());
        }

        if (!cvar_physics_threaded.GetValue() || !simulation_thread::worker.joinable())
        {
            simulation_thread::run_steps(count, simulation_thread::queued_step_size);
            return;
        }

        {
            lock_guard<mutex> lock(simulation_thread::batch_mutex);
            simulation_thread::step_count = count;
            simulation_thread::step_size  = simulation_thread::queued_step_size;
            simulation_thread::in_flight  = true;
        }
        simulation_thread::batch_ready.notify_one();
    }

    void PhysicsWorld::WaitForSimulation()
    {
        unique_lock<mutex> lock(simulation_thread::batch_mutex);
        if (!simulation_thread::in_flight)
        {
            return;
        }

        ScopedTimeBlock wait("physics_wait");
        const auto wait_start = chrono::steady_clock::now();
        simulation_thread::batch_done.wait(lock, [] { return !simulation_thread::in_flight; });
        step_statistics.wait_ms = static_cast<float>(simulation_thread::elapsed_ms(wait_start));
    }

    PhysicsWorld::StepStatistics PhysicsWorld::GetStepStatistics()
    {
        return step_statistics;
    }

    void PhysicsWorld::DrawDebugVisualization()
    {
        const bool wants_visualization =
            cvar_physics.GetValueAs<bool>() &&
            !Engine::IsFlagSet(EngineMode::Playing) &&
            !ProgressTracker::IsLoading();

        // the parameters have to be live before the simulate call that fills the buffer, and off again
        // the moment they are not needed, they are not free
        static bool visualization_enabled = false;
        if (visualization_enabled != wants_visualization)
        {
            lock_guard<recursive_mutex> lock(physx_mutex);
            set_visualization_enabled(wants_visualization);
            visualization_enabled = wants_visualization;
        }

        if (!wants_visualization)
        {
            return;
        }

        lock_guard<recursive_mutex> lock(physx_mutex);

        // physx emits a line per triangle of every visualised shape, so a terrain grid has to be clipped
        // to what is around the camera, the horizontal reach matches the distance at which static bodies
        // deactivate so the box shows everything that is actually simulating near you
        {
            Vector3 centre = Vector3::Zero;
            if (Camera* camera = World::GetCamera())
            {
                centre = ToPhysicsPosition(camera->GetEntity()->GetPosition());
            }

            const float reach_horizontal = 80.0f;
            const float reach_vertical   = 300.0f; // the editor camera often sits well above the ground
            scene->setVisualizationCullingBox(PxBounds3(
                PxVec3(centre.x - reach_horizontal, centre.y - reach_vertical, centre.z - reach_horizontal),
                PxVec3(centre.x + reach_horizontal, centre.y + reach_vertical, centre.z + reach_horizontal)
            ));
        }

        scene->simulate(numeric_limits<float>::min());
#if defined(__EMSCRIPTEN__)
        while (dispatcher->Assist())
        {
        }
#endif
        scene->fetchResults(true);

        const PxRenderBuffer& rb = scene->getRenderBuffer();
        for (PxU32 i = 0; i < rb.getNbLines(); i++)
        {
            const PxDebugLine& line = rb.getLines()[i];
            Vector3 start(line.pos0.x, line.pos0.y, line.pos0.z);
            Vector3 end(line.pos1.x, line.pos1.y, line.pos1.z);
            Color color(
                ((line.color0 >> 16) & 0xFF) / 255.0f,
                ((line.color0 >> 8) & 0xFF) / 255.0f,
                (line.color0 & 0xFF) / 255.0f
            );
            Renderer::DrawLine(ToWorldPosition(start), ToWorldPosition(end), color, color);
        }
    }

    void PhysicsWorld::AddActor(PxRigidActor* actor)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        if (actor && scene && !actor->getScene())
        {
            scene->addActor(*actor);
        }
    }

    Vector3 PhysicsWorld::GetOrigin()
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        return Vector3(scene_origin.offset.x, scene_origin.offset.y, scene_origin.offset.z);
    }

    Vector3 PhysicsWorld::ToPhysicsPosition(const Vector3& position) { return position - GetOrigin(); }
    Vector3 PhysicsWorld::ToWorldPosition(const Vector3& position) { return position + GetOrigin(); }

    void PhysicsWorld::RebaseOrigin(const Vector3& focus)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        if (!scene) return;
        const PxVec3 shift = scene_origin.Update(*scene, PxVec3(focus.x, focus.y, focus.z));
        if (!shift.isZero()) Physics::ShiftOrigin(Vector3(shift.x, shift.y, shift.z));
    }

    void PhysicsWorld::RemoveActor(PxRigidActor* actor)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        if (actor && scene && actor->getScene() == scene)
        {
            scene->removeActor(*actor);
            // PhysX commits buffered query changes before the next query. Flushing
            // after every streamed collider repeatedly rebuilds the same pruner.
        }
    }

    Vector3 PhysicsWorld::GetGravity()
    {
        // read the cpu side settings, physx treats a concurrent NpScene access as undefined and corrupts its pruner
        return Vector3(0.0f, settings::gravity, 0.0f);
    }

    void* PhysicsWorld::GetScene()
    {
        return static_cast<void*>(scene);
    }

    void* PhysicsWorld::GetPhysics()
    {
        return static_cast<void*>(physics);
    }

    recursive_mutex& PhysicsWorld::GetMutex()
    {
        return physx_mutex;
    }
    
    float PhysicsWorld::GetFixedTimeStep()
    {
        return 1.0f / settings::hz;
    }

    void PhysicsWorld::SetCollisionFilter(CollisionFilter filter)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        collision_filter = filter;
    }

    void PhysicsWorld::SetContactModifier(PxContactModifyCallback* modifier, PxCCDContactModifyCallback* ccd_modifier)
    {
        lock_guard<recursive_mutex> lock(GetMutex());
        if (scene && (scene->getContactModifyCallback() != modifier || scene->getCCDContactModifyCallback() != ccd_modifier))
        {
            scene->setContactModifyCallback(modifier);
            scene->setCCDContactModifyCallback(ccd_modifier);
        }
    }

    void PhysicsWorld::SetContactObserver(ContactObserver observer)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        contact_observer = observer;
    }

    void PhysicsWorld::RegisterStepCallback(const void* owner, const function<void(float)>& callback)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        if (!owner || !callback)
        {
            return;
        }

        callback_generations[owner] = ++callback_revision;
        for (StepCallback& entry : step_callbacks)
        {
            if (entry.owner == owner)
            {
                entry.callback = callback;
                return;
            }
        }

        step_callbacks.push_back({ owner, callback });
    }

    void PhysicsWorld::UnregisterStepCallback(const void* owner)
    {
        lock_guard<recursive_mutex> lock(physx_mutex);
        callback_generations.erase(owner);
        ++callback_revision;
        step_callbacks.erase(remove_if(step_callbacks.begin(), step_callbacks.end(), [owner](const StepCallback& entry) { return entry.owner == owner; }), step_callbacks.end());
    }

    void PhysicsWorld::RaycastStaticHeights(const Vector3* origins, float* heights, uint32_t count, float max_distance, float miss_height)
    {
        // Keep one scene and origin for the entire batch. Workers only read the
        // scene and write separate output ranges while the caller holds the lock.
        lock_guard<recursive_mutex> lock(physx_mutex);
        const PxVec3 offset = scene_origin.offset;
        auto trace = [&](uint32_t first, uint32_t last)
        {
            const PxQueryFilterData filter(PxQueryFlag::eSTATIC);
            for (uint32_t i = first; i < last; ++i)
            {
                const Vector3& p = origins[i];
                PxRaycastBuffer hit;
                const bool blocked = scene && scene->raycast(PxVec3(p.x, p.y, p.z) - offset, PxVec3(0, -1, 0),
                    max_distance, hit, PxHitFlag::eDEFAULT, filter) && hit.hasBlock;
                heights[i] = blocked ? hit.block.position.y + offset.y : miss_height;
            }
        };

        if (count < 64)
            trace(0, count);
        else
            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
            {
                trace(first * 16, min(count, last * 16));
            }, (count + 15) / 16);
    }

    bool PhysicsWorld::RaycastStatic(const Vector3& origin, const Vector3& direction, float max_distance, Vector3& hit_position)
    {
        Entity* unused = nullptr;
        return RaycastStatic(origin, direction, max_distance, hit_position, unused);
    }

    bool PhysicsWorld::RaycastStatic(const Vector3& origin, const Vector3& direction, float max_distance, Vector3& hit_position, Entity*& hit_entity)
    {
        PhysicsRaycastHit hit;
        const bool did_hit = RaycastStatic(
            origin,
            direction,
            max_distance,
            hit
        );
        hit_position = hit.position;
        hit_entity = hit.entity;
        return did_hit;
    }

    bool PhysicsWorld::RaycastStatic(
        const Vector3& origin,
        const Vector3& direction,
        float max_distance,
        PhysicsRaycastHit& hit_result,
        Entity* ignored_entity
    )
    {
        hit_result = PhysicsRaycastHit();
        if (!scene)
        {
            return false;
        }

        lock_guard<recursive_mutex> scene_lock(physx_mutex);
        const Vector3 local_origin = ToPhysicsPosition(origin);
        PxVec3 px_origin(local_origin.x, local_origin.y, local_origin.z);
        PxVec3 px_direction(direction.x, direction.y, direction.z);
        px_direction.normalize();

        PxRaycastBuffer hit;
        class QueryFilter : public PxQueryFilterCallback
        {
        public:
            explicit QueryFilter(Entity* ignored_entity)
                : m_ignored_entity(ignored_entity)
            {
            }

            PxQueryHitType::Enum preFilter(
                const PxFilterData&,
                const PxShape*,
                const PxRigidActor* actor,
                PxHitFlags&
            ) override
            {
                Entity* hit_entity =
                    actor && actor->userData
                    ? static_cast<Entity*>(actor->userData)
                    : nullptr;
                for (
                    Entity* current = hit_entity;
                    current != nullptr;
                    current = current->GetParent()
                )
                {
                    if (current == m_ignored_entity)
                    {
                        return PxQueryHitType::eNONE;
                    }
                }
                return PxQueryHitType::eBLOCK;
            }

            PxQueryHitType::Enum postFilter(
                const PxFilterData&,
                const PxQueryHit&,
                const PxShape*,
                const PxRigidActor*
            ) override
            {
                return PxQueryHitType::eBLOCK;
            }

        private:
            Entity* m_ignored_entity = nullptr;
        };

        // Without an excluded subtree every static hit blocks. Leave those
        // rays on PhysX's built-in closest-hit path, including the weather grid.
        PxQueryFilterData filter_data(PxQueryFlag::eSTATIC);
        if (ignored_entity)
            filter_data.flags |= PxQueryFlag::ePREFILTER;
        QueryFilter filter(ignored_entity);

        if (
            scene->raycast(
                px_origin,
                px_direction,
                max_distance,
                hit,
                PxHitFlag::eDEFAULT,
                filter_data,
                ignored_entity ? &filter : nullptr
            ) &&
            hit.hasBlock
        )
        {
            hit_result.position = ToWorldPosition(Vector3(
                hit.block.position.x,
                hit.block.position.y,
                hit.block.position.z
            ));
            hit_result.normal = Vector3(
                hit.block.normal.x,
                hit.block.normal.y,
                hit.block.normal.z
            ).Normalized();
            hit_result.distance = hit.block.distance;

            if (hit.block.actor && hit.block.actor->userData)
            {
                hit_result.entity =
                    static_cast<Entity*>(hit.block.actor->userData);
            }

            return true;
        }

        return false;
    }

    bool PhysicsWorld::BoxCastStatic(const Vector3& origin, const Vector3& direction, const Vector3& half_extents, float max_distance, PhysicsRaycastHit& hit)
    {
        hit = PhysicsRaycastHit();
        if (!scene || max_distance <= 0.0f || direction.LengthSquared() < 1e-8f || half_extents.x <= 0.0f || half_extents.y <= 0.0f || half_extents.z <= 0.0f)
            return false;
        lock_guard<recursive_mutex> scene_lock(physx_mutex);
        const Vector3 local = ToPhysicsPosition(origin);
        const Vector3 forward = direction.Normalized();
        const Quaternion rotation = Quaternion::FromLookRotation(forward);
        const PxTransform pose(PxVec3(local.x, local.y, local.z), PxQuat(rotation.x, rotation.y, rotation.z, rotation.w));
        PxSweepBuffer result;
        if (!scene->sweep(PxBoxGeometry(half_extents.x, half_extents.y, half_extents.z), pose,
            PxVec3(forward.x, forward.y, forward.z), max_distance, result, PxHitFlag::eDEFAULT, PxQueryFilterData(PxQueryFlag::eSTATIC)))
            return false;
        if (!result.hasBlock) return false;
        hit.position = ToWorldPosition(Vector3(result.block.position.x, result.block.position.y, result.block.position.z));
        hit.normal = Vector3(result.block.normal.x, result.block.normal.y, result.block.normal.z);
        hit.distance = result.block.distance;
        hit.entity = result.block.actor ? static_cast<Entity*>(result.block.actor->userData) : nullptr;
        return true;
    }

    bool PhysicsWorld::SphereCast(const Vector3& origin, const Vector3& direction, float radius, float max_distance, uint32_t ignored_collision_group, Vector3& hit_position, float& hit_distance, Entity*& hit_entity)
    {
        hit_entity   = nullptr;
        hit_distance = max_distance;

        if (!scene || radius <= 0.0f || max_distance <= 0.0f || direction.LengthSquared() <= 0.0f)
        {
            return false;
        }

        const Vector3 normalized_direction =
            direction.Normalized();
        Vector3 right = Vector3::Cross(
            normalized_direction,
            Vector3::Up
        );
        if (right.LengthSquared() <= 0.0001f)
        {
            right = Vector3::Right;
        }
        else
        {
            right.Normalize();
        }

        const array<Vector3, 5> ray_origins =
        {
            origin,
            origin + right * radius,
            origin - right * radius,
            origin + Vector3::Up * radius,
            origin - Vector3::Up * radius
        };

        bool did_hit = false;
        for (const Vector3& ray_origin : ray_origins)
        {
            PhysicsRaycastHit ray_hit;
            if (
                RaycastStatic(
                    ray_origin,
                    normalized_direction,
                    max_distance,
                    ray_hit
                ) &&
                ray_hit.distance < hit_distance
            )
            {
                did_hit = true;
                hit_position = ray_hit.position;
                hit_distance = ray_hit.distance;
                hit_entity = ray_hit.entity;
            }
        }

        (void)ignored_collision_group;
        return did_hit;
    }
}
