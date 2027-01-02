// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "road_details.h"
#include "../../car/car.h"
#include "../../car/car_physics.h"
#include "../../commands/console/console_commands.h"
#include "../../physics/physics_world.h"
#include "../components/camera.h"
#include "../components/physics.h"
#include <physx/PxPhysicsAPI.h>
#include <unordered_map>

namespace spartan::breakable_signs
{
    using namespace math;

    inline TConsoleVar<float> respawn_distance("game.sign_respawn_distance", 150.0f,
        "metres from the player and camera before a knocked down sign or delineator can be replanted");

    // Only the cars' immediate surroundings need actors. The rest of the island
    // stays in the same render batches as the road bake and traffic plan.
    constexpr float cell_size = 20.0f;
    enum class Kind { Delineator, Chevron, Board, Warning, Stop, Yield };
    struct Part
    {
        uint64_t entity;
        uint32_t index;
    };
    struct Sign
    {
        Vector3 base;
        Kind kind;
        uint32_t first, count;
    };
    struct Body
    {
        physx::PxRigidDynamic* actor = nullptr;
        physx::PxFixedJoint* mount = nullptr;
        std::vector<Instance> originals;
        Matrix inverse_rest;
        Vector3 position;
        bool settled = false;
        bool nearby = false;
    };

    inline std::vector<Part> parts;
    inline std::vector<Sign> signs;
    inline std::unordered_multimap<uint64_t, uint32_t> grid;
    inline std::unordered_map<uint32_t, Body> bodies;
    inline physx::PxMaterial* material = nullptr;
    inline bool indexed = false;

    inline int cell(float p) { return static_cast<int>(std::floor(p / cell_size)); }
    inline uint64_t key(int x, int z) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(z); }

    inline void add(Kind kind, const Vector3& base, uint32_t first)
    {
        grid.emplace(key(cell(base.x), cell(base.z)), static_cast<uint32_t>(signs.size()));
        signs.push_back({base, kind, first, static_cast<uint32_t>(parts.size()) - first});
    }

    inline Render* batch(Entity* entity)
    {
        Render* render = entity ? entity->GetComponent<Render>() : nullptr;
        return render && render->HasInstancing() ? render : nullptr;
    }

    inline void index_road(Entity* group)
    {
        using namespace road_guardrail;
        std::array<Render*, ModuleCount> modules = {};
        for (Entity* child : group->GetChildren())
        {
            const Module m = InstanceModule(child->GetObjectName());
            if (m >= Delineator && m < ModuleCount) modules[m] = batch(child);
        }
        auto pair = [&](Kind kind, Module post, Module face)
        {
            Render* pole = modules[post];
            Render* plate = modules[face];
            if (!pole || !plate || pole->GetInstanceCount() != plate->GetInstanceCount()) return;
            const Matrix world = pole->GetEntity()->GetMatrix();
            for (uint32_t i = 0; i < pole->GetInstanceCount(); ++i)
            {
                const uint32_t first = static_cast<uint32_t>(parts.size());
                parts.push_back({pole->GetEntity()->GetObjectId(), i});
                parts.push_back({plate->GetEntity()->GetObjectId(), i});
                add(kind, pole->GetInstancePosition(i, world), first);
            }
        };
        pair(Kind::Delineator, Delineator, DelineatorLens);
        pair(Kind::Chevron, ChevronPost, ChevronFace);
        pair(Kind::Board, BoardPost, BoardFace);

        // Left and right warning plates share one post batch. Each batch has
        // its own origin, so match their feet in world space on this road.
        Render* pole = modules[WarningPost];
        if (!pole) return;
        const Matrix world = pole->GetEntity()->GetMatrix();
        for (Render* plate : {modules[BendLeft], modules[BendRight]})
        {
            if (!plate) continue;
            const Matrix frame = plate->GetEntity()->GetMatrix();
            for (uint32_t i = 0; i < plate->GetInstanceCount(); ++i)
            {
                const Vector3 base = plate->GetInstancePosition(i, frame);
                for (uint32_t j = 0; j < pole->GetInstanceCount(); ++j)
                {
                    if (Vector3::DistanceSquared(base, pole->GetInstancePosition(j, world)) > 0.001f) continue;
                    const uint32_t first = static_cast<uint32_t>(parts.size());
                    parts.push_back({pole->GetEntity()->GetObjectId(), j});
                    parts.push_back({plate->GetEntity()->GetObjectId(), i});
                    add(Kind::Warning, base, first);
                    break;
                }
            }
        }
    }

    inline void index_traffic(Entity* root)
    {
        const auto& name = root->GetObjectName();
        const Kind kind = name == "stop" ? Kind::Stop : name == "yield" ? Kind::Yield :
            (name == "left" || name == "right") ? Kind::Board : Kind::Warning;
        std::vector<Entity*> meshes{root};
        root->GetDescendants(&meshes);
        std::erase_if(meshes, [](Entity* e) { return !batch(e); });
        if (meshes.empty()) return;
        Render* pole = batch(meshes.front());
        const Matrix world = meshes.front()->GetMatrix();
        for (uint32_t i = 0; i < pole->GetInstanceCount(); ++i)
        {
            const uint32_t first = static_cast<uint32_t>(parts.size());
            for (Entity* mesh : meshes) parts.push_back({mesh->GetObjectId(), i});
            add(kind, pole->GetInstancePosition(i, world), first);
        }
    }

    // A post, its metal pan and the reflective sheet can all have different
    // local origins. Rotate the original world transforms about one rigid body.
    inline void place(const Sign& sign, const Body& body, const Matrix* motion)
    {
        for (uint32_t j = 0; j < body.originals.size(); ++j)
        {
            const Part& part = parts[sign.first + j];
            Entity* entity = World::GetEntityById(part.entity);
            Render* render = batch(entity);
            if (!render || part.index >= render->GetInstanceCount()) continue;
            Instance value = body.originals[j];
            if (motion)
            {
                const Matrix world = entity->GetMatrix();
                value.SetMatrix(value.GetMatrix() * world * (*motion) * world.Inverted());
            }
            render->SetInstance(part.index, value);
        }
    }

    inline void release(Body& body)
    {
        if (body.mount) body.mount->release();
        else PhysicsWorld::RemoveCollisionInterest(body.actor);
        PhysicsWorld::RemoveActor(body.actor);
        body.actor->release();
    }

    inline void Clear(bool restore)
    {
        std::lock_guard lock(PhysicsWorld::GetMutex());
        for (auto& [id, body] : bodies)
        {
            if (restore) place(signs[id], body, nullptr);
            release(body);
        }
        if (material) material->release();
        material = nullptr;
        bodies.clear();
        parts.clear();
        signs.clear();
        grid.clear();
        indexed = false;
    }

    inline bool plant(const Sign& sign, Body& body, physx::PxPhysics& physics)
    {
        using namespace physx;
        const Part& foot = parts[sign.first];
        Render* render = batch(World::GetEntityById(foot.entity));
        if (!render || foot.index >= render->GetInstanceCount()) return false;
        const auto orientation = render->GetInstance(foot.index, true).GetRotation();
        const auto p = PhysicsWorld::ToPhysicsPosition(sign.base);
        const PxTransform pose(PxVec3(p.x, p.y, p.z), PxQuat(orientation.x, orientation.y, orientation.z, orientation.w));
        if (!pose.isValid()) return false;
        if (!material) material = physics.createMaterial(0.55f, 0.4f, 0.18f);
        if (!material) return false;
        PxRigidDynamic* actor = physics.createRigidDynamic(pose);
        if (!actor) return false;

        // Simulation shapes only. Neither a wheel ray nor a road height probe
        // should mistake the sign for the road. Sizes follow the road kit in metres.
        auto box = [&](float x, float y, float z, float width, float height, float depth)
        {
            PxShape* shape = physics.createShape(PxBoxGeometry(width * 0.5f, height * 0.5f, depth * 0.5f),
                *material, true, PxShapeFlag::eSIMULATION_SHAPE);
            if (!shape) return false;
            shape->setLocalPose(PxTransform(PxVec3(x, y, z)));
            shape->setSimulationFilterData(PxFilterData(0, 0, physics_collision_sign_mount, 0));
            const bool attached = actor->attachShape(*shape);
            shape->release();
            return attached;
        };
        const bool plastic = sign.kind == Kind::Delineator;
        const bool board = sign.kind == Kind::Board;
        const bool low = board || sign.kind == Kind::Chevron;
        const float mass = plastic ? 2.5f : board ? 32.0f : low ? 10.0f : 15.0f;
        bool built;
        if (plastic)
        {
            built = box(0, 0.5f, 0, 0.12f, 1.0f, 0.07f);
        }
        else
        {
            const float height = low ? 1.60f : sign.kind == Kind::Stop ? 3.24f : sign.kind == Kind::Yield ? 3.12f : 2.96f;
            const float size = low ? 0.60f : 0.85f;
            auto post = [&](float x) { return box(x, height * 0.5f, 0, 0.062f, height, 0.062f); };
            built = (board ? post(-0.78f) && post(0.78f) : post(0)) &&
                box(0, low ? 1.35f : height - size * 0.5f, -0.05f, board ? 2.4f : size, size, 0.055f);
        }
        if (!built || !PxRigidBodyExt::setMassAndUpdateInertia(*actor, mass))
        {
            actor->release();
            return false;
        }
        actor->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, true);
        actor->setMaxAngularVelocity(35.0f);
        actor->setMaxDepenetrationVelocity(4.0f);
        actor->setAngularDamping(0.35f);
        // Hold the base until the solver loads it beyond its shear force or
        // bending moment. A plastic marker yields before a steel signpost.
        PxFixedJoint* mount = PxFixedJointCreate(physics, nullptr, pose, actor, PxTransform(PxIdentity));
        if (!mount)
        {
            actor->release();
            return false;
        }
        mount->setBreakForce(plastic ? 1800.0f : board ? 22000.0f : 11000.0f,
                             plastic ? 300.0f : board ? 4500.0f : 2200.0f);
        PhysicsWorld::AddActor(actor);
        actor->putToSleep();
        body.actor = actor;
        body.mount = mount;
        body.position = sign.base;
        body.inverse_rest = Matrix(sign.base, orientation, Vector3::One).Inverted();
        return true;
    }

    inline bool update(const Sign& sign, Body& body)
    {
        using namespace physx;
        if (body.mount)
        {
            if (!(body.mount->getConstraintFlags() & PxConstraintFlag::eBROKEN)) return body.nearby;
            body.mount->release();
            body.mount = nullptr;
            // The solver already transferred the impulse at the point of contact.
            // Let the loose sign roll over the road and collide with other objects.
            PxShape* shapes[3];
            const PxU32 count = body.actor->getShapes(shapes, 3);
            for (PxU32 i = 0; i < count; ++i) shapes[i]->setSimulationFilterData(PxFilterData());
            for (uint32_t i = 0; i < sign.count; ++i)
            {
                const Part& part = parts[sign.first + i];
                Render* render = batch(World::GetEntityById(part.entity));
                if (!render || part.index >= render->GetInstanceCount()) return false;
                body.originals.push_back(render->GetInstanceData(part.index));
            }
        }
        const bool asleep = body.actor->isSleeping();
        if (asleep && body.settled) return true;
        body.settled = asleep;
        const PxTransform pose = body.actor->getGlobalPose();
        if (!pose.isValid()) return false;
        body.position = PhysicsWorld::ToWorldPosition(Vector3(pose.p.x, pose.p.y, pose.p.z));
        PhysicsWorld::SetCollisionInterest(body.actor, body.position, 4.0f);
        const Matrix motion = body.inverse_rest * Matrix(body.position, Quaternion(pose.q.x, pose.q.y, pose.q.z, pose.q.w), Vector3::One);
        place(sign, body, &motion);
        return true;
    }

    inline void Tick()
    {
        if (!Engine::IsPlayingUnpaused() || World::IsLoadingFromFile() || World::IsPreparing() || !World::GetCamera()) return;
        if (!indexed)
        {
            for (const auto& road : road_details::roads)
                if (Entity* group = World::GetEntityById(road.detail_id)) index_road(group);
            for (Entity* root : World::GetEntitiesWithTag("traffic_signs")) index_traffic(root);
            indexed = true;
        }
        if (signs.empty()) return;

        const Vector3 camera = World::GetCamera()->GetEntity()->GetPosition();
        Vector3 player = camera;
        const auto cars = Car::GetAll();
        for (Car* car : cars)
            if (car && car->IsOccupied() && car->GetRootEntity()) player = car->GetRootEntity()->GetPosition();
        const float range = std::max(50.0f, respawn_distance.GetValue());
        auto far = [&](const Vector3& p)
        {
            return Vector3::DistanceSquared(p, player) > range * range && Vector3::DistanceSquared(p, camera) > range * range;
        };

        std::lock_guard lock(PhysicsWorld::GetMutex());
        auto* physics = static_cast<physx::PxPhysics*>(PhysicsWorld::GetPhysics());
        if (!physics || !PhysicsWorld::GetScene()) return;
        for (auto& [id, body] : bodies) body.nearby = false;
        for (Car* car : cars)
        {
            Entity* root = car ? car->GetRootEntity() : nullptr;
            if (!root || !root->IsActive()) continue;
            const Vector3 center = root->GetPosition();
            if (far(center)) continue;
            // Distant traffic follows splines without a simulated chassis.
            Physics* chassis = root->GetComponent<Physics>();
            if (!chassis || !CarPhysics::Get(*chassis).IsVehicleSimulationActive()) continue;
            const int x = cell(center.x), z = cell(center.z);
            for (int i = x - 1; i <= x + 1; ++i)
            for (int j = z - 1; j <= z + 1; ++j)
            {
                const auto [begin, end] = grid.equal_range(key(i, j));
                for (auto it = begin; it != end; ++it)
                {
                    const uint32_t id = it->second;
                    const Sign& sign = signs[id];
                    const float d2 = Vector3::DistanceSquared(center, sign.base);
                    if (d2 > cell_size * cell_size) continue;
                    auto found = bodies.find(id);
                    if (found != bodies.end()) found->second.nearby = true;
                    else if (d2 < 14.0f * 14.0f)
                    {
                        Body body;
                        if (plant(sign, body, *physics))
                        {
                            body.nearby = true;
                            bodies.emplace(id, std::move(body));
                        }
                    }
                }
            }
        }
        for (auto it = bodies.begin(); it != bodies.end();)
        {
            const Sign& sign = signs[it->first];
            Body& body = it->second;
            if (!update(sign, body) || (!body.nearby && far(sign.base) && far(body.position)))
            {
                place(sign, body, nullptr);
                release(body);
                it = bodies.erase(it);
            }
            else ++it;
        }
    }
}
