/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include <mutex>
#include <vector>
#include <functional>
#include "../math/vector3.h"
#include "../math/bounding_box.h"
//==========================

namespace physx
{
    class PxRigidActor;
    struct PxContactPairHeader;
    struct PxContactPair;
    class PxContactModifyCallback;
    class PxCCDContactModifyCallback;
}

namespace spartan
{
    class Entity;

    // word2 tags used by the simulation filter shader
    constexpr uint32_t physics_collision_character    = 1;
    constexpr uint32_t physics_collision_vehicle      = 2;
    constexpr uint32_t physics_collision_pedestrian   = 3;
    constexpr uint32_t physics_collision_ragdoll      = 4;
    constexpr uint32_t physics_collision_destructible = 5;
    constexpr uint32_t physics_collision_sign_mount   = 6;

    // Application policy; filter tags/groups are opaque to the physics backend.
    struct PhysicsCollisionResponse
    {
        bool suppress = false;
        bool report_contacts = false;
        bool report_velocity = false;
        bool modify_static_contacts = false; // hand contacts with static geometry to the contact modifier
    };

    struct PhysicsRaycastHit
    {
        math::Vector3 position = math::Vector3::Zero;
        math::Vector3 normal = math::Vector3::Up;
        Entity* entity = nullptr;
        float distance = 0.0f;
    };

    struct PhysicsContact
    {
        Entity* entity_a = nullptr;
        Entity* entity_b = nullptr;
        math::Vector3 position = math::Vector3::Zero;
        math::Vector3 normal = math::Vector3::Up;
        math::Vector3 impulse = math::Vector3::Zero;
        math::Vector3 relative_velocity = math::Vector3::Zero; // actor A minus B at the contact, before solving
        uint32_t tracked_actor_mask = 0; // bit 0: A, bit 1: B; selected by the contact observer
        math::Vector3 actor_local_position[2] = {}; // contact-time actor space, before later substeps move the car
    };

    class PhysicsWorld
    {
    public:
        static void Initialize();
        static void Shutdown();
        // Tick decides how many fixed steps this frame owes, Simulate hands them to the physics thread
        // after World::Tick, WaitForSimulation joins them, physx must not be touched unlocked in between
        static void Tick();
        static void Simulate();
        static void WaitForSimulation();
        static void DrawDebugVisualization();

        struct StepStatistics
        {
            uint32_t steps = 0;
            float simulated_seconds = 0.0f; // time advanced by the completed batch, including time scale
            uint32_t assisted_tasks = 0;
            uint32_t active_bodies = 0;
            uint32_t active_constraints = 0;
            uint32_t solver_rows = 0;
            uint32_t contact_pairs = 0;
            float simulation_ms = 0.0f; // whole batch on the physics thread
            float callbacks_ms = 0.0f;  // step callbacks (vehicle force models) inside the batch
            float wait_ms = 0.0f;       // main thread blocked on the batch
        };
        // Counts from the last completed frame; scene counts are per-step peaks.
        static StepStatistics GetStepStatistics();
        static uint64_t GetBatchRevision(); // one per batch of steps, static collision stays the same within one

        static void AddActor(physx::PxRigidActor* actor);
        static void RemoveActor(physx::PxRigidActor* actor);

        static math::Vector3 GetGravity();
        // Non-camera simulation participants need scenery collision too.
        static void SetCollisionInterest(const void* owner, const math::Vector3& position, float radius);
        static void RemoveCollisionInterest(const void* owner);
        static bool HasCollisionInterests();
        static uint64_t GetCollisionInterestRevision();
        struct CollisionInterest { const void* owner; math::Vector3 position; float radius; };
        static const std::vector<CollisionInterest>& GetCollisionInterests();
        static bool IsCollisionAreaCovered(const math::BoundingBox& bounds, float extra_radius);
        static bool IsCollisionRelevant(const math::BoundingBox& bounds, float extra_radius = 0.0f);
        static void* GetScene();
        static void* GetPhysics();
        
        static float GetFixedTimeStep();

        // Invoked on the physics worker during contact reporting. Install before simulation;
        // return bits 0/1 to retain actor A/B contacts even when the other actor has no entity.
        using ContactObserver = uint32_t (*)(const physx::PxContactPairHeader&, const physx::PxContactPair*, uint32_t);
        static void SetContactObserver(ContactObserver observer);
        using CollisionFilter = PhysicsCollisionResponse (*)(uint32_t tag_a, uint32_t group_a, uint32_t tag_b, uint32_t group_b);
        // Install before creating actors; unchanged for the lifetime of a simulation.
        static void SetCollisionFilter(CollisionFilter filter);
        // Edits contacts before they are solved, runs on physics workers. Both must outlive the scene.
        static void SetContactModifier(physx::PxContactModifyCallback* modifier, physx::PxCCDContactModifyCallback* ccd_modifier);


        // force model hooks, invoked once per fixed simulation step before scene simulation
        static void RegisterStepCallback(const void* owner, const std::function<void(float)>& callback);
        static void UnregisterStepCallback(const void* owner);

        // contacts from the last physics ticks, valid until the next physics tick
        static const std::vector<PhysicsContact>& GetFrameContacts();

        // cast a ray against static geometry and return the closest hit position
        static bool RaycastStatic(const math::Vector3& origin, const math::Vector3& direction, float max_distance, math::Vector3& hit_position);

        // cast a ray against static geometry and return the closest hit position + the entity that was hit
        static bool RaycastStatic(const math::Vector3& origin, const math::Vector3& direction, float max_distance, math::Vector3& hit_position, Entity*& hit_entity);
        static bool RaycastStatic(const math::Vector3& origin, const math::Vector3& direction, float max_distance, PhysicsRaycastHit& hit, Entity* ignored_entity = nullptr);
        static void RaycastStaticHeights(const math::Vector3* origins, float* heights, uint32_t count, float max_distance, float miss_height);
        // Sweep a road-aligned body corridor; unlike sparse rays this detects thin obstacles between the flanks.
        static bool BoxCastStatic(const math::Vector3& origin, const math::Vector3& direction, const math::Vector3& half_extents, float max_distance, PhysicsRaycastHit& hit);

        static bool SphereCast(const math::Vector3& origin, const math::Vector3& direction, float radius, float max_distance, uint32_t ignored_collision_group, math::Vector3& hit_position, float& hit_distance, Entity*& hit_entity);

        // serializes every PxScene, PxRigidActor and PxShape access, recursive so nested helpers can re-enter
        static std::recursive_mutex& GetMutex();
        static math::Vector3 GetOrigin();
        static math::Vector3 ToPhysicsPosition(const math::Vector3& world_position);
        static math::Vector3 ToWorldPosition(const math::Vector3& physics_position);
        static void RebaseOrigin(const math::Vector3& world_focus);
    };
}
