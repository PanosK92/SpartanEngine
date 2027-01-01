/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===========================
#include "world.h"
#include "world_systems.h"
#include "player_motion.h"
#include "entity.h"
#include "components/animator.h"
#include "components/camera.h"
#include "components/physics.h"
#include "components/render.h"
#include "../animation/steering_grip.h"
#include "../animation/steering_rim.h"
#include "../car/car.h"
#include "../car/car_presets.h"
#include "../car/car_physics.h"
#include "../car/car_simulation.h"
#include "../core/engine.h"
#include "../core/thread_pool.h"
#include "../file_system/file_system.h"
#include "../geometry/mesh.h"
#include "../math/helper.h"
#include "../math/quaternion.h"
#include "../math/vector3.h"
#include "../physics/physics_world.h"
#include "../resource/resource_cache.h"
#include "../scripting/scripting.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
//======================================

namespace spartan::player_body
{
    namespace detail
    {
        using player_motion::eye_up;
        using player_motion::eye_forward;
        using player_motion::palm_along;
        using player_motion::palm_depth;
        constexpr float stand_back      = 0.10f; // how far behind the camera his eyes stay on foot, so a look down sees a chest and not inside it

        // Octants clockwise from forward, matching tools/animation/bake_motion.py
        constexpr const char* directions[] = {"", "_fr", "_r", "_br", "_b", "_bl", "_l", "_fl"};

        // the foot: from the ankle joint forward to the ball, and from the sole up to the joint
        constexpr float ball_along      = 0.12f;
        constexpr float sole_depth      = 0.09f;

        constexpr float reach_time      = 0.35f; // seconds for hands and feet to settle on the controls

        struct BindFrame
        {
            math::Vector3 position    = math::Vector3::Zero;
            math::Quaternion rotation = math::Quaternion::Identity;
            math::Quaternion frame    = math::Quaternion::Identity;
        };

        inline float smoothstep(float x)
        {
            x = std::clamp(x, 0.0f, 1.0f);
            return x * x * (3.0f - 2.0f * x);
        }

        // Angles are measured from nine and three o'clock, positive about the
        // column towards the driver. Only the travelling hand can leave the rim.
        struct SteeringHands
        {
            float angle[2] = {};
            float target[2] = {};
            float velocity[2] = {};
            float wheel = 0.0f;
            float prediction = 0.0f;
            float still = 0.0f;
            float phase = 0.0f;
            float planted = 0.0f;
            int moving = -1;
            int previous = -1;
            bool ready = false;

            float opening() const
            {
                return smoothstep(phase / 0.30f) * smoothstep((1.0f - phase) / 0.30f);
            }

            // The wheel can spin through the grip faster than an arm can follow.
            // Limit both the planted wrist and the free wrist, including reversals.
            void follow(int hand, float dt)
            {
                constexpr float speed = 210.0f;         // degrees/s
                constexpr float acceleration = 1600.0f; // degrees/s^2
                const float change = acceleration * dt;
                const float distance = target[hand] - angle[hand];
                // Leave a step for integration before braking to the target.
                const float stop = std::sqrt(2.0f * acceleration * std::abs(distance) + change * change) - change;
                const float desired = std::copysign(std::min(speed, stop), distance);
                velocity[hand] += std::clamp(desired - velocity[hand], -change, change);
                angle[hand] += velocity[hand] * dt;
            }

            void advance(float current, float dt, float home, bool shifting)
            {
                const float rest[] = { home, -home };
                if (!ready)
                {
                    for (int i = 0; i < 2; ++i)
                        target[i] = angle[i] = rest[i];
                    wheel = current;
                    ready = true;
                }
                if (dt <= 0.0f)
                    return;

                // Discard lost motion after a stall or a column reset. Keep the
                // wrists continuous and finish any reach already in progress.
                const float delta = std::remainder(current - wheel, 360.0f);
                wheel = current;
                const bool reset = dt > 0.15f || std::abs(delta) > 2000.0f * dt + 5.0f;
                if (reset)
                {
                    target[0] = rest[0];
                    target[1] = rest[1];
                    previous = -1;
                    prediction = 0.0f;
                    dt = std::min(dt, 0.15f);
                }

                // Compensate for one frame of IK latency without leading a release.
                const float speed = reset ? 0.0f : std::clamp(delta / dt, -320.0f, 320.0f);
                const float ahead = speed * std::min(dt, 1.0f / 30.0f);
                const float correction = std::clamp(ahead - prediction, -180.0f * dt, 180.0f * dt);
                prediction += correction;
                const float direction = speed >= 0.0f ? 1.0f : -1.0f;
                const float bias = std::clamp(speed / 180.0f, -1.0f, 1.0f);
                constexpr float center[] = { 20.0f, -20.0f };
                constexpr float half_arc = 26.0f;
                constexpr float reach_seconds = 0.40f;
                constexpr float hold_seconds = 0.12f;

                // Integrate in time, independent of how far the rim travelled.
                const int count = static_cast<int>(std::ceil(dt * 180.0f));
                const float step = (reset ? 0.0f : delta + correction) / count;
                const float elapsed = dt / count;
                for (int n = 0; n < count; ++n)
                {
                    still = std::abs(speed) < 2.0f ? still + elapsed : 0.0f;
                    planted = std::max(0.0f, planted - elapsed);
                    if (moving < 0 && !shifting && planted <= 0.0f)
                    {
                        const float left = direction * (angle[0] - center[0]);
                        const float right = direction * (angle[1] - center[1]);
                        int lead = left > right ? 0 : 1;
                        // After one reach, the other hand normally runs out of
                        // travel first. Alternate even when both hit the stop.
                        if (previous >= 0 && std::abs(left - right) < 5.0f)
                            lead = 1 - previous;
                        if (std::abs(speed) >= 2.0f && std::max(left, right) >= half_arc - 4.0f)
                        {
                            moving = lead;
                        }
                        else if (still >= 0.35f && (previous >= 0 || std::abs(wheel) < 1.0f))
                        {
                            // Small turns with both hands planted need no exchange.
                            const float a = std::abs(angle[0] - rest[0]);
                            const float b = std::abs(angle[1] - rest[1]);
                            if (std::max(a, b) > 8.0f)
                                moving = a > b ? 0 : 1;
                            else
                            {
                                target[0] = rest[0];
                                target[1] = rest[1];
                                previous = -1;
                            }
                        }
                        if (moving >= 0)
                            phase = 0.0f;
                    }

                    for (int i = 0; i < 2; ++i)
                    {
                        if (i == moving && phase >= 0.12f && phase < 0.66f)
                        {
                            // Open before pulling away. A reversal may redirect the
                            // reach but cannot restart it or rush the fingers closed.
                            target[i] = rest[i] + std::abs(bias) * (center[i] - rest[i]) - bias * 20.0f;
                        }
                        else if (shifting && i == 1)
                            target[i] = rest[i];
                        else
                        {
                            // Follow the rim through release and pick up its motion
                            // again as the fingers close, before the next exchange.
                            const float contact = i == moving ? 1.0f - opening() : 1.0f;
                            target[i] = std::clamp(target[i] + step * contact, center[i] - half_arc, center[i] + half_arc);
                        }
                        follow(i, elapsed);
                    }
                    if (moving >= 0)
                    {
                        phase = std::min(1.0f, phase + elapsed / reach_seconds);
                        if (phase >= 1.0f)
                        {
                            previous = moving;
                            moving = -1;
                            planted = hold_seconds;
                        }
                    }
                }
            }
        };

        struct ColumnFrame
        {
            math::Vector3 position = math::Vector3::Zero;
            math::Vector3 axis     = math::Vector3::Forward;
            math::Vector3 left     = math::Vector3::Right;
            float radius = 0.0f;
            float tube = 0.0f;
            float rotation = 0.0f;
        };

        struct PreloadState
        {
            std::atomic<bool> completed{ false };
            std::atomic<bool> succeeded{ false };
            std::atomic<bool> cancelled{ false };
            std::shared_ptr<Mesh> mesh;
        };

        struct State
        {
            std::shared_ptr<Mesh> mesh;
            std::shared_ptr<PreloadState> preload;
            std::string model_path;
            Entity* root                  = nullptr;
            Animator* animator            = nullptr;
            std::vector<Entity*> head_entities;

            math::Vector3 pelvis          = math::Vector3::Zero;
            BindFrame bind_hand_left;
            BindFrame bind_hand_right;
            BindFrame bind_foot_left;
            BindFrame bind_foot_right;

            bool started                  = false;
            bool load_failed              = false;
            int visible                   = -1;
            int head_visible              = -1;
            std::string clip;
            std::string mode;
            bool has_strides              = false;
            bool moving_jump              = false;
            float airborne                = 0.0f;
            float landing                 = 0.0f;
            float last_seated             = 0.0f;
            math::Vector3 velocity        = math::Vector3::Zero;
            float speed                   = 0.0f;
            float reach                   = 0.0f;
            SteeringHands hands;
            uint64_t wheel_id = 0;
            steering_grip::SteeringRim rim;
            float brake                   = 0.0f;
            float clutch                  = 0.0f;
            int last_gear                 = -1;
            float shift_hold              = 0.0f;
            float shift                   = 0.0f;
            float touch                   = 0.0f; // the right hand on its way to something on the dash
            HandPose touch_pose           = HandPose::None;
            bool has_last_position        = false;
            math::Vector3 last_position   = math::Vector3::Zero;
            bool has_facing               = false;
            math::Vector3 facing          = math::Vector3::Forward;
            bool has_lean                 = false;
            float lean                    = 0.0f;
            float face_in_view            = 0.0f; // seconds a close camera has had the driver's head in frame
            bool photo                    = false; // photo mode decides what of him is drawn
            bool photo_head               = false; // what it found, put back when it closes
            bool photo_groom              = false;
        };

        inline State state;

        inline bool is_head_part_name(const std::string& name)
        {
            return name == "head" || name == "hair" || name == "eyes" ||
                name.rfind("head_", 0) == 0 || name.rfind("hair_", 0) == 0 || name.rfind("eyes_", 0) == 0 ||
                name.rfind("eyelash", 0) == 0 || name.rfind("eyebrow", 0) == 0 || name.rfind("beard", 0) == 0 ||
                name.rfind("teeth", 0) == 0 || name.rfind("caruncle", 0) == 0 || name.rfind("tearline", 0) == 0;
        }

        inline bool flat_direction(const math::Vector3& v, math::Vector3& out)
        {
            const float length = std::sqrt(v.x * v.x + v.z * v.z);
            if (length < 0.0001f)
            {
                return false;
            }
            out = math::Vector3(v.x / length, 0.0f, v.z / length);
            return true;
        }

        inline float axis_turn_sign()
        {
            static const float sign = (math::Quaternion::FromAxisAngle(math::Vector3::Up, math::pi_div_2) * math::Vector3::Forward).x > 0.0f ? 1.0f : -1.0f;
            return sign;
        }

        inline const math::Quaternion& turn_around()
        {
            static const math::Quaternion q = math::Quaternion::FromAxisAngle(math::Vector3::Up, math::pi);
            return q;
        }

        inline BindFrame make_bind_frame(Animator* animator, const char* joint, const math::Vector3& along, const math::Vector3& back)
        {
            BindFrame frame;
            frame.position = animator->GetJointPosition(joint);
            frame.rotation = animator->GetJointRotation(joint);
            frame.frame    = math::Quaternion::FromLookRotation(along, back);
            return frame;
        }

        inline void play_clip(const char* name, bool loop)
        {
            if (!state.animator || state.clip == name)
            {
                return;
            }
            state.animator->SetLoop(loop);
            if (state.animator->Play(name))
            {
                state.clip = name;
            }
        }

        inline void show_head(bool visible)
        {
            const int desired = visible ? 1 : 0;
            if (state.head_visible == desired)
            {
                return;
            }
            state.head_visible = desired;
            for (Entity* entity : state.head_entities)
            {
                if (!entity)
                {
                    continue;
                }
                // StrandHair owns source mesh visibility. Reactivating those
                // cards here draws two hair styles on top of one another.
                if (Render* render = entity->GetComponent<Render>())
                {
                    render->SetFlag(RenderFlags::ExcludeFromPrimaryCamera, !visible);
                }
            }
        }

        inline void show_body(bool visible)
        {
            const int desired = visible ? 1 : 0;
            if (state.visible != desired)
            {
                state.visible = desired;
                if (state.root)
                {
                    state.root->SetActive(visible);
                }
            }
        }

        inline Car* get_occupied_car()
        {
            for (Car* car : Car::GetAll())
            {
                if (car && car->IsOccupied())
                {
                    return car;
                }
            }
            return nullptr;
        }

        inline bool is_player_camera(Camera* camera)
        {
            if (!camera || !camera->GetEntity() || !camera->GetFlag(CameraFlags::PhysicalBodyAnimation))
            {
                return false;
            }
            Entity* parent = camera->GetEntity()->GetParent();
            if (!parent)
            {
                return false;
            }
            Physics* physics = parent->GetComponent<Physics>();
            return physics && physics->GetBodyType() == BodyType::Controller && physics->IsEnabled();
        }

        inline bool read_car_driver_motion(uint64_t car_id, float& out_seated)
        {
            return scripting::read_car_driver_motion(car_id, out_seated);
        }

        inline void cancel_preload()
        {
            if (state.preload)
            {
                state.preload->cancelled.store(true, std::memory_order_release);
                state.preload.reset();
            }
        }

        inline bool adopt_mesh(const std::shared_ptr<Mesh>& mesh)
        {
            World::ProcessPendingAdditions();

            Entity* root = mesh ? mesh->GetRootEntity() : nullptr;
            if (!mesh || !root || !World::EntityExists(root))
            {
                return false;
            }

            root->SetObjectName("player_body");
            root->SetTransient(true);

            state.head_entities.clear();
            std::vector<Entity*> descendants;
            root->GetDescendants(&descendants);
            for (Entity* entity : descendants)
            {
                if (!entity)
                {
                    continue;
                }
                entity->SetTransient(true);
                Entity* parent = entity->GetParent();
                if (entity->GetComponent<Render>() && (is_head_part_name(entity->GetObjectName()) || (parent && is_head_part_name(parent->GetObjectName()))))
                {
                    state.head_entities.push_back(entity);
                }
            }

            Animator* animator = root->GetComponent<Animator>();
            if (!animator)
            {
                animator = root->AddComponent<Animator>();
            }
            if (!animator)
            {
                state.load_failed = true;
                return false;
            }

            // The shirt stays visible in first person. Keep the same cloth simulation as the example.
            animator->SetStrandHairEnabled(false);
            animator->SetLatePlacement(true);
            animator->SetProceduralEyesEnabled(false);
            animator->SetBoneEntitiesEnabled(false);

            // ensure rest pose is evaluated before reading bind joints
            animator->ApplyBindPose();
            animator->SetSkinInactiveBindPose(false);

            state.mesh     = mesh;
            state.root     = root;
            state.animator = animator;
            state.has_strides = animator->GetClipDuration("stride_walk") > 0.0f;

            // the rest pose, read before any clip plays: he stands in a t-pose, palms down, toes forward
            state.pelvis          = animator->GetJointPosition("pelvis");
            state.bind_hand_left  = make_bind_frame(animator, "hand.l", (animator->GetJointPosition("middle_01.l") - animator->GetJointPosition("hand.l")).Normalized(), math::Vector3::Up);
            state.bind_hand_right = make_bind_frame(animator, "hand.r", (animator->GetJointPosition("middle_01.r") - animator->GetJointPosition("hand.r")).Normalized(), math::Vector3::Up);
            state.bind_foot_left  = make_bind_frame(animator, "foot.l", math::Vector3(0.0f, 0.0f, -1.0f), math::Vector3::Up);
            state.bind_foot_right = make_bind_frame(animator, "foot.r", math::Vector3(0.0f, 0.0f, -1.0f), math::Vector3::Up);
            return true;
        }

        inline bool load()
        {
            if (state.root && World::EntityExists(state.root) && state.animator)
            {
                return true;
            }
            if (state.load_failed)
            {
                return false;
            }

            const std::string model_path = world_systems::GetPlayerModel();
            if (state.preload)
            {
                if (!state.preload->completed.load(std::memory_order_acquire))
                {
                    return false;
                }

                std::shared_ptr<PreloadState> finished = std::move(state.preload);
                if (!finished->succeeded.load(std::memory_order_acquire) || !adopt_mesh(finished->mesh))
                {
                    SP_LOG_WARNING("player_body: failed to load %s", model_path.c_str());
                    state.load_failed = true;
                    return false;
                }
                return true;
            }

            state.model_path = model_path;
            if (std::shared_ptr<Mesh> cached = ResourceCache::GetByPath<Mesh>(model_path))
            {
                Entity* cached_root = cached->GetRootEntity();
                if (cached_root && World::EntityExists(cached_root))
                {
                    return adopt_mesh(cached);
                }
                // cached mesh lost its root entity across world teardown, drop it before reloading
                ResourceCache::Remove(cached);
            }

            // First-person movement also works without a visible body. Only
            // require a rig if the project explicitly selected one.
            if (world_systems::GetConfig().player_model.empty() && !FileSystem::Exists(model_path))
            {
                state.load_failed = true;
                return false;
            }

            uint32_t flags = Mesh::GetDefaultFlags();
            flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale);
            flags &= ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);
            flags |= static_cast<uint32_t>(MeshFlags::ImportBackground);
            // Authored grooms bind by source vertex and triangle.
            flags |= static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry);

            auto preload = std::make_shared<PreloadState>();
            state.preload = preload;
            ThreadPool::AddTask([preload, flags, model_path]()
            {
                World::EntityBatch entity_batch;
                bool succeeded = false;
                if (!preload->cancelled.load(std::memory_order_acquire))
                {
                    std::shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(model_path, flags);
                    Entity* root = mesh ? mesh->GetRootEntity() : nullptr;
                    if (mesh && root)
                    {
                        root->SetObjectName("player_body");
                        root->SetTransient(true);
                        root->SetActive(false);
                        std::vector<Entity*> descendants;
                        root->GetDescendants(&descendants);
                        for (Entity* entity : descendants)
                        {
                            if (entity)
                            {
                                entity->SetTransient(true);
                            }
                        }
                        preload->mesh = std::move(mesh);
                        succeeded = true;
                    }
                }
                entity_batch.Commit();
                preload->succeeded.store(succeeded, std::memory_order_release);
                preload->completed.store(true, std::memory_order_release);
            });
            return false;
        }

        inline void start_session()
        {
            // A Play-time script can override the model chosen during world
            // preparation. Leave the previous hidden rig with its mesh cache.
            if (!state.model_path.empty() && state.model_path != world_systems::GetPlayerModel())
            {
                cancel_preload();
                state = {};
            }
            if (!load())
            {
                return;
            }
            state.started          = true;
            state.visible          = -1;
            state.head_visible     = -1;
            state.clip.clear();
            state.mode.clear();
            state.speed            = 0.0f;
            state.reach            = 0.0f;
            state.brake            = 0.0f;
            state.clutch           = 0.0f;
            state.has_last_position  = false;
            state.has_lean         = false;
            state.lean             = 0.0f;

            state.animator->SetBlendDuration(0.2f);
            state.animator->SetSpeed(1.0f);
            show_body(true);
            show_head(false);
            play_clip(state.has_strides ? "stand_idle" : "idle", true);
        }

        inline void hide_session()
        {
            if (!state.root || !state.animator)
            {
                return;
            }
            if (state.mode != "hidden")
            {
                state.mode = "hidden";
                state.animator->ClearLimbIk();
                state.animator->SetFootIkEnabled(false);
            }
            show_body(false);
        }

        inline void track_velocity(const math::Vector3& position, float dt)
        {
            math::Vector3 velocity = math::Vector3::Zero;
            if (state.has_last_position && dt > 0.0f)
            {
                velocity = (position - state.last_position) / dt;
                velocity.y = 0.0f;
                if (velocity.LengthSquared() > 144.0f) // teleport
                {
                    velocity = math::Vector3::Zero;
                }
            }
            state.last_position = position;
            state.has_last_position = true;
            state.velocity = math::Vector3::Lerp(state.velocity, velocity, 1.0f - std::exp(-18.0f * dt));
            state.speed = state.velocity.Length();
        }

        inline int stride_direction(const math::Vector3& forward)
        {
            const float side = forward.z * state.velocity.x - forward.x * state.velocity.z;
            return player_motion::direction(side, math::Vector3::Dot(forward, state.velocity));
        }

        inline void play_stride(const char* gait, int octant, float rate)
        {
            Animator* animator = state.animator;
            const std::string next = std::string(gait) + directions[octant];
            animator->SetSpeed(rate);
            if (state.clip != next)
            {
                const bool moving = state.clip.rfind("stride_", 0) == 0;
                const float duration = moving ? animator->GetClipDuration(state.clip) : 0.0f;
                animator->SetBlendDuration(0.18f);
                animator->SetLoop(true);
                if (animator->PlayAtPhase(next, duration > 0.0f ? animator->GetTime() / duration : 0.0f))
                {
                    state.clip = next;
                }
            }
        }

        inline void tick_on_foot(Entity* camera_entity, float dt)
        {
            Animator* animator            = state.animator;
            // The capsule moves with the player. The camera also moves with the head bob.
            Entity* player                = camera_entity->GetParent();
            Physics* controller           = player->GetComponent<Physics>();
            const math::Vector3 position  = player->GetPosition();
            math::Vector3 forward         = state.has_facing ? state.facing : math::Vector3::Forward;
            if (flat_direction(camera_entity->GetForward(), forward))
            {
                state.facing     = forward;
                state.has_facing = true;
            }

            if (state.mode != "on_foot")
            {
                state.mode             = "on_foot";
                state.airborne         = 0.0f;
                state.landing          = 0.0f;
                state.velocity         = math::Vector3::Zero;
                state.has_last_position  = false;
                state.has_lean         = false;
                animator->ClearLimbIk();
                animator->SetBlendDuration(0.2f);
                animator->SetFootIkEnabled(true);
                animator->SetFootIkWeight(1.0f);
                animator->SetClothExposure(1.0f);
                animator->SetMinSkinInterval(1u);
            }

            const float eye = controller->GetControllerTopLocal().y;
            const bool standing = eye > 0.71f;
            const bool grounded = controller->IsGrounded();

            track_velocity(position, dt);

            if (!grounded)
            {
                if (state.airborne == 0.0f)
                {
                    state.moving_jump = state.speed > 0.5f;
                }
                state.airborne += dt;
                state.landing = 0.0f;
            }
            else
            {
                const float recovery = state.speed > 0.5f ? 0.13f : 0.34f;
                state.landing = state.airborne > 0.15f ? recovery : std::clamp(state.landing - dt, 0.0f, recovery);
                state.airborne = 0.0f;
            }

            // A stationary portrait uses the same posture without offsetting
            // the body to counteract head motion for a first-person camera.
            const bool portrait = standing && state.speed < .16f && World::GetCameraFocusDistance() > 0.f;
            animator->SetFootIkEnabled(grounded && !portrait);
            animator->SetSpeed(1.0f);
            const bool crouch = !standing && state.has_strides;
            if (portrait)
            {
                animator->SetBlendDuration(.2f);
                play_clip(state.has_strides ? "stand_idle" : "idle", true);
            }
            else if (state.airborne > 0.018f)
            {
                animator->SetBlendDuration(0.12f);
                play_clip(state.has_strides ? (state.moving_jump ? "leap_flight" : "jump_flight") : "air_jump", false);
            }
            else if (!crouch && state.landing > 0.0f)
            {
                animator->SetBlendDuration(0.09f);
                play_clip(state.has_strides ? (state.moving_jump ? "leap_recover" : "jump_recover") : "air_land", false);
            }
            else if (state.speed < 0.16f)
            {
                animator->SetBlendDuration(0.22f);
                play_clip(crouch ? "crouch_idle" : state.has_strides ? "stand_idle" : "idle", true);
            }
            else
            {
                const int octant = stride_direction(forward);
                const float walk = player_motion::speed(octant, crouch, false);
                const float run = player_motion::speed(octant, crouch, true);
                const bool was_running = state.clip.find("run") != std::string::npos;
                const bool running = !crouch && state.speed > walk + (run - walk) * (was_running ? 0.35f : 0.55f);
                if (state.has_strides)
                {
                    const char* gait = crouch ? "stride_low" : running ? "stride_run" : "stride_walk";
                    play_stride(gait, octant, std::clamp(state.speed / (running ? run : walk), 0.25f, 1.18f));
                }
                else
                {
                    animator->SetBlendDuration(0.2f);
                    play_clip(running ? "run" : "walk", true);
                    animator->SetSpeed(std::clamp(state.speed / (running ? 6.3f : 1.25f), 0.5f, 1.8f));
                }
            }

            // he stands on the ground under the camera, facing where it looks, his eyes a little behind it however far the clip leans him
            // The eye rests 13 cm below the capsule top (Physics::GetControllerTopLocal).
            const float feet = position.y - (eye + 0.13f) + (grounded ? animator->GetFootIkGroundOffset() : 0.0f);
            const float lean = eye_forward - animator->GetJointPosition("head").z;
            if (state.has_lean)
            {
                state.lean += (lean - state.lean) * std::clamp(dt * 12.0f, 0.0f, 1.0f);
            }
            else
            {
                state.lean     = lean;
                state.has_lean = true;
            }
            const float back = portrait ? player_motion::portrait_back : state.lean + stand_back;
            state.root->SetRotation(math::Quaternion::FromLookRotation(math::Vector3(-forward.x, 0.0f, -forward.z), math::Vector3::Up));
            state.root->SetPosition(math::Vector3(position.x - forward.x * back, feet, position.z - forward.z * back));

            show_body(standing || crouch);
            show_head(World::GetActiveCameraOverride() != nullptr);
        }

        // a target a car anchor gives a hand or a foot, in the body's own space: where the end joint goes and how it turns
        inline void limb_target(const BindFrame& bind, const math::Vector3& position, const math::Quaternion& rotation, float along, float depth, math::Vector3& out_joint, math::Quaternion& out_rotation)
        {
            const math::Quaternion to_model = state.root->GetRotation().Inverse();
            const math::Vector3 joint       = position - (rotation * math::Vector3::Forward) * along + (rotation * math::Vector3::Up) * depth;
            const math::Quaternion turned   = to_model * rotation;
            out_joint                       = to_model * (joint - state.root->GetPosition());
            out_rotation                    = turned * bind.frame.Inverse() * bind.rotation;
        }

        inline void measure_wheel(Entity* wheel, Entity* column, float radius, float tube, float offset)
        {
            // The anchor follows the rotating part, whose children include
            // the rim, trim and spokes. Work locally to retain millimetres
            // of precision even when the car is kilometres from the origin.
            Entity* part = wheel->GetParent();
            if (!part || part == column->GetParent())
            {
                state.rim = {};
                return;
            }
            const math::Matrix to_anchor = wheel->GetLocalMatrix().Inverted();
            const math::Vector3 scale = wheel->GetScale();
            std::vector<Entity*> pieces;
            part->GetDescendants(&pieces);
            pieces.push_back(part);
            std::vector<math::Vector3> triangles;
            std::vector<RHI_Vertex_PosTexNorTan> vertices;
            std::vector<uint32_t> indices;
            for (Entity* piece : pieces)
            {
                Render* render = piece->GetComponent<Render>();
                if (!render || !render->GetMesh())
                    continue;
                vertices.clear();
                indices.clear();
                if (!render->GetMesh()->ReadGeometry(render->GetSubMeshIndex(), &indices, &vertices))
                    continue;

                math::Matrix transform;
                for (Entity* p = piece; p != part; p = p->GetParent())
                    transform *= p->GetLocalMatrix();
                transform *= to_anchor;
                for (size_t i = 0; i + 2 < indices.size(); i += 3)
                {
                    if (std::max({ indices[i], indices[i + 1], indices[i + 2] }) >= vertices.size())
                        continue;
                    for (size_t j = i; j < i + 3; ++j)
                    {
                        math::Vector3 point = (vertices[indices[j]].get_position() * transform) * scale;
                        point.z -= offset;
                        triangles.push_back(point);
                    }
                }
            }
            if (!state.rim.build(triangles, radius, tube))
                SP_LOG_WARNING("No continuous steering rim on '%s', using the driver's circular grip", part->GetObjectName().c_str());
        }

        inline bool track_wheel(Car* car, ColumnFrame& out_column, float dt)
        {
            Entity* wheel  = car->GetDriverAnchor("wheel");
            Entity* column = car->GetDriverAnchor("column");
            const auto* definition = car->GetDefinition();
            if (!wheel || !column || !definition || definition->rim_radius <= 0.0f || definition->rim_tube <= 0.0f)
            {
                state.hands = {};
                return false;
            }
            const math::Vector3 axis = column->GetRotation() * math::Vector3::Forward;
            const math::Vector3 zero = column->GetRotation() * math::Vector3::Up;
            const math::Vector3 now  = wheel->GetRotation() * math::Vector3::Up;
            const float angle = std::atan2(math::Vector3::Dot(math::Vector3::Cross(zero, now), axis), math::Vector3::Dot(zero, now)) * math::rad_to_deg;
            out_column.position = column->GetPosition() + axis * definition->rim_offset;
            out_column.axis = axis;
            out_column.left = math::Vector3::Cross(zero, axis);
            out_column.radius = definition->rim_radius;
            out_column.tube = definition->rim_tube;
            out_column.rotation = angle * math::deg_to_rad;
            if (state.wheel_id != wheel->GetObjectId())
            {
                state.wheel_id = wheel->GetObjectId();
                state.hands = {};
                measure_wheel(wheel, column, out_column.radius, out_column.tube, definition->rim_offset);
            }
            state.hands.advance(angle, dt, definition->grip_angle_deg, state.shift > 0.001f || state.touch > 0.001f);
            return true;
        }

        inline void tick_hand(Car* car, const ColumnFrame* column, const char* name, const BindFrame& bind, IkLimb limb, float weight, const char* shift_anchor = nullptr, float shift_blend = 0.0f, const math::Vector3& arc_up = math::Vector3::Up, float touch_blend = 0.0f)
        {
            Entity* anchor = car->GetDriverAnchor(name);
            if (!anchor || weight <= 0.0f)
            {
                state.animator->SetLimbIk(limb, math::Vector3::Zero, math::Quaternion::Identity, 0.0f);
                state.animator->SetHandGrip(limb, 0.0f, 0.0f, 0.0f);
                state.animator->SetHandPose(limb, HandPose::None, 0.0f);
                state.animator->SetArmRelax(limb, 0.0f);
                return;
            }
            math::Vector3 position    = anchor->GetPosition();
            math::Quaternion rotation = anchor->GetRotation();
            float opening = 0.0f;
            float tube = 0.0f;
            float bend_radius = 0.0f;
            if (column)
            {
                const int side = limb == IkLimb::HandLeft ? 0 : 1;
                const float angle = state.hands.angle[side] * math::deg_to_rad * axis_turn_sign();
                const math::Vector3 radial = math::Quaternion::FromAxisAngle(column->axis, angle) * (side == 0 ? column->left : -column->left);
                // The hands follow the existing reach and release timing.
                // Sample what is physically under each hand, even when the
                // wheel turns faster than a planted wrist can follow.
                const float local_angle = state.hands.angle[side] * math::deg_to_rad - column->rotation + (side ? math::pi : 0.0f);
                const auto rim = state.rim.sample(local_angle, column->radius, column->tube);
                const math::Vector3 outward = (radial - math::Vector3::Cross(column->axis, radial) * rim.slope).Normalized();
                tube = rim.tube;
                bend_radius = 1.0f / std::max(0.5f, rim.curvature);
                // Approach the rim with an open hand. Keep the palm clear
                // of the tube until the wrist has nearly reached its target.
                opening = 1.0f - smoothstep((weight - 0.55f) / 0.45f);
                float lift = 4.0f * weight * (1.0f - weight);
                if (state.hands.moving == side)
                {
                    const float t = state.hands.phase;
                    opening = std::max(opening, state.hands.opening());
                    // Start and end the lift at zero speed as the fingers wrap.
                    const float arc = 4.0f * t * (1.0f - t);
                    lift = std::max(lift, arc * arc);
                }
                const math::Vector3 forward = steering_grip::palm_direction(column->axis, outward, side == 0 ? 1.0f : -1.0f);
                const math::Vector3 up = steering_grip::palm_up(column->axis, outward);
                rotation = math::Quaternion::FromLookRotation(forward, up);
                const math::Vector3 contact = column->position + radial * rim.radius + column->axis * rim.depth;
                position = contact + forward * (palm_along - steering_grip::along)
                         + up * (tube + steering_grip::depth - palm_depth)
                         + (outward * 0.031f + column->axis * 0.061f) * lift;
            }

            float blend = 0.0f;
            if (shift_anchor && shift_blend > 0.001f)
            {
                if (Entity* shifter = car->GetDriverAnchor(shift_anchor))
                {
                    blend    = smoothstep(shift_blend);
                    position = math::Vector3::Lerp(position, shifter->GetPosition(), blend) + arc_up * (0.045f * std::sin(math::pi * blend));
                    rotation = math::Quaternion::Lerp(rotation, shifter->GetRotation(), blend);
                }
            }

            const float shifted = blend;
            float fingers = 0.0f;
            float let_go  = 0.0f;
            if (touch_blend > 0.001f)
            {
                if (Entity* touched = car->GetDriverAnchor("reach"))
                {
                    // the fingertip goes to the anchor, so the palm stays back by what that pose puts in front of it
                    const float near_blend          = smoothstep(touch_blend);
                    const math::Quaternion aimed    = touched->GetRotation();
                    const math::Vector3 fingertip   = aimed * (bind.frame.Inverse() * state.animator->GetHandPoseContact(limb, state.touch_pose));
                    const math::Vector3 palm        = touched->GetPosition() - fingertip + (aimed * math::Vector3::Forward) * palm_along - (aimed * math::Vector3::Up) * palm_depth;
                    position = math::Vector3::Lerp(position, palm, near_blend) + arc_up * (0.035f * std::sin(math::pi * near_blend));
                    rotation = math::Quaternion::Lerp(rotation, aimed, near_blend);
                    blend    = std::max(blend, near_blend);
                    // the whole reach, a finger that curls in a fraction of it looks like it snaps
                    fingers  = smoothstep(touch_blend / 0.92f);
                    // let go of the rim early and only half way, a flat hand in between would flick the little finger out and back
                    let_go   = 0.55f * std::sin(math::pi * std::sqrt(near_blend));
                }
            }
            state.animator->SetHandPose(limb, state.touch_pose, fingers * weight);

            math::Vector3 joint;
            math::Quaternion turned;
            limb_target(bind, position, rotation, palm_along, palm_depth, joint, turned);

            // the grip stays under the pointing hand, so the fingers go from one to the other and not through the seated clip
            const float release = std::max({ opening, std::sin(math::pi * shifted), let_go });
            state.animator->SetHandGrip(limb, tube, 1.0f - release, column ? weight * (1.0f - shifted) : 0.0f, bend_radius);
            state.animator->SetLimbIk(limb, joint, turned, weight);
            state.animator->SetArmRelax(limb, blend);
        }

        inline void tick_foot(Car* car, Entity* seat, const BindFrame& bind, IkLimb limb, const char* idle_anchor, const char* press_anchor, float pressed, float weight, float plant)
        {
            Entity* idle  = car->GetDriverAnchor(idle_anchor);
            Entity* press = car->GetDriverAnchor(press_anchor);
            Entity* from  = idle ? idle : press;
            Entity* to    = press ? press : idle;
            if (!from || (weight <= 0.0f && plant <= 0.0f))
            {
                state.animator->SetLimbIk(limb, math::Vector3::Zero, math::Quaternion::Identity, 0.0f);
                return;
            }
            const math::Vector3 position    = math::Vector3::Lerp(from->GetPosition(), to->GetPosition(), pressed);
            const math::Quaternion rotation = math::Quaternion::Lerp(from->GetRotation(), to->GetRotation(), pressed);
            math::Vector3 joint;
            math::Quaternion turned;
            limb_target(bind, position, rotation, ball_along, -sole_depth, joint, turned);
            // The camera descends below standing height before the legs clear
            // the sill. Bend at the knees against the road, then carry each
            // boot up to its own pedal without changing the scripted eye path.
            if (plant > 0.0f && weight < 1.0f)
            {
                const math::Quaternion body = state.root->GetRotation();
                const math::Quaternion to_model = body.Inverse();
                const math::Vector3 origin = state.root->GetPosition();
                math::Vector3 ankle = origin + body * bind.position;
                // As the hips move inboard, keep the planted boot outside the bodywork.
                Entity* chassis = car->GetRootEntity();
                if (const auto* definition = car->GetDefinition())
                {
                    math::Vector3 out = chassis->GetLeft();
                    if (math::Vector3::Dot(seat->GetPosition() - chassis->GetPosition(), out) < 0.0f)
                        out = -out;
                    const float side = math::Vector3::Dot(ankle - chassis->GetPosition(), out);
                    ankle += out * std::max(0.0f, definition->performance.width * 0.5f + ball_along - side);
                }
                PhysicsRaycastHit hit;
                if (PhysicsWorld::RaycastStatic(ankle + math::Vector3::Up, -math::Vector3::Up, 2.0f, hit) && hit.normal.y > 0.5f)
                {
                    const math::Vector3 up = to_model * math::Vector3::Up;
                    const float height = bind.position.y + state.animator->GetFootIkGroundOffset();
                    const math::Vector3 support = to_model * (hit.position - origin) + up * height;
                    const math::Quaternion flat = math::Quaternion::FromRotation(math::Vector3::Up, to_model * hit.normal) * bind.rotation;
                    // Lift before crossing the sill. Guide the knee forward when
                    // the folded leg would otherwise flip its bend plane.
                    const float lift = std::max(height, std::min(seat->GetPosition().y - hit.position.y, state.pelvis.y * 0.5f));
                    const float arc = smoothstep(weight / 0.25f) * smoothstep((1.0f - weight) / 0.65f);
                    const math::Vector3 knee = chassis->GetForward() * state.pelvis.y + chassis->GetLeft() * bind.position.x;
                    state.animator->SetLimbIkPole(limb, state.pelvis + to_model * knee + up * lift);
                    joint = math::Vector3::Lerp(support, joint, weight) + up * (lift * arc);
                    turned = math::Quaternion::Lerp(flat, turned, weight);
                    weight = std::max(weight, plant);
                }
            }
            state.animator->SetLimbIk(limb, joint, turned, weight);
        }

        // where the seat anchor puts him: his hip joint on it, facing its forward, his back along its up
        inline void seat_pose(Entity* seat, math::Vector3& out_position, math::Quaternion& out_rotation)
        {
            out_rotation = seat->GetRotation() * turn_around();
            out_position = seat->GetPosition() - out_rotation * state.pelvis;
        }

        // where the camera puts him while it carries his head in or out: his eyes at the camera, his feet below them
        inline void follow_pose(Entity* camera_entity, math::Vector3& out_position, math::Quaternion& out_rotation)
        {
            math::Vector3 forward = state.has_facing ? state.facing : math::Vector3::Forward;
            flat_direction(camera_entity->GetForward(), forward);
            out_rotation = math::Quaternion::FromLookRotation(math::Vector3(-forward.x, 0.0f, -forward.z), math::Vector3::Up);
            const math::Vector3 head = state.animator->GetJointPosition("head");
            const math::Vector3 eye(head.x, head.y + eye_up, head.z - eye_forward);
            out_position = camera_entity->GetPosition() - out_rotation * eye;
        }

        // The entry spline holds seated at zero for the walk to the door.
        // Measure that walk relative to the car, excluding chassis movement.
        inline void tick_door_approach(Entity* car_root, Entity* camera_entity, float dt)
        {
            const math::Quaternion to_car = car_root->GetRotation().Inverse();
            track_velocity(to_car * (camera_entity->GetPosition() - car_root->GetPosition()), dt);
            math::Vector3 forward;
            if (state.speed > 0.16f && flat_direction(to_car * camera_entity->GetForward(), forward))
            {
                const int octant = stride_direction(forward);
                const float walk = player_motion::speed(octant, false, false);
                play_stride("stride_walk", octant, std::clamp(state.speed / walk, 0.25f, 1.5f));
            }
            else
            {
                state.animator->SetSpeed(1.0f);
                play_clip("stand_idle", true);
            }
        }

        inline void tick_in_car(Car* car, Entity* seat, Entity* camera_entity, float dt)
        {
            Animator* animator = state.animator;
            Entity* car_root   = car->GetRootEntity();
            float seated       = 1.0f;
            const bool has_motion = car_root && read_car_driver_motion(car_root->GetObjectId(), seated);
            // Once inside the cabin the fabric moves with the vehicle's frame of reference.
            state.animator->SetClothExposure(has_motion ? 1.0f - smoothstep(seated) : 0.0f);

            if (state.mode != "in_car")
            {
                state.mode        = "in_car";
                state.last_seated = 0.0f;
                state.has_last_position = false;
                state.velocity    = math::Vector3::Zero;
                state.hands       = {};
                state.reach       = 0.0f;
                state.last_gear   = -1;
                state.shift_hold  = 0.0f;
                state.shift       = 0.0f;
                state.touch       = 0.0f;
                animator->SetFootIkEnabled(false);
                animator->SetBlendDuration(0.25f);
            }

            if (has_motion && state.has_strides && seated == 0.0f && state.last_seated == 0.0f)
            {
                tick_door_approach(car_root, camera_entity, dt);
            }
            else if (has_motion)
            {
                const bool exiting = seated < state.last_seated || (seated == state.last_seated &&
                    (state.clip == "drive" || state.clip == "car_exit"));
                const char* clip = exiting ? "car_exit" : "car_enter";
                const float phase = exiting ? 1.0f - seated : seated;
                animator->SetSpeed(0.0f);
                animator->SetLoop(false);
                if (state.clip != clip && animator->PlayAtPhase(clip, phase))
                {
                    state.clip = clip;
                }
                animator->SetTime(phase * animator->GetClipDuration(clip));
                state.reach = seated;
            }
            else
            {
                play_clip("drive", true);
                animator->SetSpeed(1.0f);
                state.reach = std::clamp(state.reach + dt / reach_time, 0.0f, 1.0f);
            }

            // Return the knees to the driving clip once the transfer is complete.
            if (state.last_seated < 1.0f && (!has_motion || seated >= 1.0f))
                animator->ClearLimbIk();
            state.last_seated = has_motion ? seated : 1.0f;
            math::Vector3 position;
            math::Quaternion rotation;
            seat_pose(seat, position, rotation);
            if (has_motion)
            {
                math::Vector3 follow_position;
                math::Quaternion follow_rotation;
                follow_pose(camera_entity, follow_position, follow_rotation);
                const float settle = smoothstep((seated - 0.40f) / 0.60f);
                position = math::Vector3::Lerp(follow_position, position, settle);
                rotation = math::Quaternion::Lerp(follow_rotation, rotation, settle);
            }
            state.root->SetRotation(rotation);
            state.root->SetPosition(position);

            // In the authored clips the right leg goes through the doorway
            // first. Brace with the right hand as the hips clear the sill
            // (frame 18 of 24), then bring in the outside leg and hand.
            // On exit release those outside contacts first, retaining support.
            const float weight = smoothstep(state.reach);
            const float right_hand = has_motion ? smoothstep((seated - 0.55f) / 0.25f) : weight;
            const float right_foot = has_motion ? smoothstep((seated - 0.24f) / 0.62f) : weight;
            const float left_hand  = has_motion ? smoothstep((seated - 0.77f) / 0.21f) : weight;
            const float left_foot  = has_motion ? smoothstep((seated - 0.60f) / 0.37f) : weight;
            const float plant = has_motion ? smoothstep(seated / 0.12f) : 0.0f;
            ColumnFrame column;
            const bool has_column = track_wheel(car, column, dt);
            Physics* physics = car_root ? car_root->GetComponent<Physics>() : nullptr;
            float brake_target  = 0.0f;
            float clutch_target = 0.0f;
            if (physics)
            {
                CarPhysics& car_physics = CarPhysics::Get(*physics);
                brake_target = car_physics.GetVehicleBrake() > 0.02f ? 1.0f : 0.0f;
                if (::car::Simulation* simulation = car_physics.GetVehicleSimulation())
                {
                    clutch_target = (1.0f - simulation->get_clutch()) > 0.05f ? 1.0f : 0.0f;
                }
                const int current_gear = car_physics.GetCurrentGear();
                const bool shifting    = car_physics.IsShifting();
                if (!has_motion && state.reach >= 0.85f)
                {
                    if (state.last_gear >= 0 && current_gear != state.last_gear)
                    {
                        state.shift_hold = std::max(state.shift_hold, 0.36f);
                    }
                    if (shifting)
                    {
                        state.shift_hold = std::max(state.shift_hold, 0.22f);
                    }
                    state.last_gear = current_gear;
                }
                else
                {
                    state.last_gear  = current_gear;
                    state.shift_hold = 0.0f;
                }
            }
            const float ease = std::clamp(dt * 9.0f, 0.0f, 1.0f);
            state.brake      += (brake_target - state.brake) * ease;
            state.clutch     += (clutch_target - state.clutch) * ease;
            state.shift_hold  = std::max(0.0f, state.shift_hold - dt);
            // Keep a hand on the wheel through a gear change.
            const bool can_shift = !has_column || (state.hands.moving < 0 && std::abs(state.hands.angle[0]) < 42.0f && std::abs(state.hands.prediction) < 2.0f);
            const float return_time = can_shift ? 0.22f : 0.075f;
            state.shift       = state.shift_hold > 0.0f && can_shift
                ? std::min(1.0f, state.shift + dt / 0.12f)
                : std::max(0.0f, state.shift - dt / return_time);

            // The gears come first, and a hand that is steering stays where it is.
            const bool wants_touch = car->ConsumeDriverReach(dt) > 0.0f && !has_motion && state.reach >= 0.85f;
            const bool can_touch   = can_shift && state.shift_hold <= 0.0f && state.shift <= 0.001f;
            if (wants_touch && (state.touch <= 0.001f || state.touch_pose == HandPose::None))
            {
                state.touch_pose = static_cast<HandPose>(car->GetDriverReachPose());
            }
            const bool same_pose = state.touch_pose == static_cast<HandPose>(car->GetDriverReachPose());
            state.touch = wants_touch && can_touch && same_pose ? std::min(1.0f, state.touch + dt / 0.40f) : std::max(0.0f, state.touch - dt / (can_shift ? 0.36f : 0.10f));
            car->SetDriverReachBlend(same_pose ? state.touch : 0.0f);

            const math::Vector3 seat_up = seat->GetRotation() * math::Vector3::Up;
            tick_hand(car, has_column ? &column : nullptr, "hand_left",  state.bind_hand_left,  IkLimb::HandLeft,  left_hand);
            tick_hand(car, has_column ? &column : nullptr, "hand_right", state.bind_hand_right, IkLimb::HandRight, right_hand, "hand_shifter", state.shift, seat_up, state.touch);
            tick_foot(car, seat, state.bind_foot_right, IkLimb::FootRight, "foot_throttle", "foot_brake",  smoothstep(state.brake),  right_foot, plant);
            tick_foot(car, seat, state.bind_foot_left,  IkLimb::FootLeft,  "foot_rest",     "foot_clutch", smoothstep(state.clutch), left_foot, plant);

            show_body(true);
            const bool external_camera = World::GetActiveCameraOverride() != nullptr;
            const bool show_driver_head = external_camera || (car->GetView() != CarView::Interior && !has_motion);
            show_head(show_driver_head);
            if (state.animator)
            {
                // Keep the skin in sync with the rim during an exchange even through the windscreen.
                const bool distant = show_driver_head && !state.animator->GetStrandHairEnabled();
                state.animator->SetMinSkinInterval(distant && state.hands.moving < 0 && state.hands.still > 0.22f ? 3u : 1u);
            }
        }
    }

    // The pause holds the pose, so a photo only decides what of him is drawn. The view he was
    // paused in may have hidden his head, the photo camera looks at him from outside.
    inline void TickPhoto()
    {
        using namespace detail;
        const auto& photo = world_systems::GetConfig().photo;
        if (!state.root || !state.animator || !World::EntityExists(state.root))
        {
            state.photo = false;
            return;
        }
        if (!photo.open)
        {
            if (state.photo)
            {
                state.photo = false;
                show_body(true);
                show_head(state.photo_head);
                state.animator->SetProceduralEyesEnabled(state.photo_groom);
                state.animator->SetStrandHairEnabled(state.photo_groom);
            }
            return;
        }
        if (!state.photo)
        {
            if (state.visible != 1)
            {
                return;
            }
            state.photo       = true;
            state.photo_head  = state.head_visible == 1;
            state.photo_groom = state.animator->GetStrandHairEnabled();
        }
        show_body(photo.driver_visible);
        if (!photo.driver_visible)
        {
            return;
        }
        show_head(true);
        Camera* view = World::GetCamera();
        const math::Vector3 head = state.root->GetPosition() + state.root->GetRotation() * state.animator->GetJointPosition("head");
        const float range = state.animator->GetStrandHairEnabled() ? 9.0f : 8.0f;
        const bool close  = view && view->GetEntity() && (view->GetEntity()->GetPosition() - head).LengthSquared() < range * range;
        state.animator->SetProceduralEyesEnabled(close);
        state.animator->SetStrandHairEnabled(close);
    }

    // Start after companion scripts choose the model, in parallel with terrain
    // preparation. Do not claim an existing authored rig for the editor camera.
    inline void BeginPreparation()
    {
        using namespace detail;
        if (!state.preload && !state.root && !state.load_failed &&
            is_player_camera(World::GetGameplayCamera()) &&
            !ResourceCache::GetByPath<Mesh>(world_systems::GetPlayerModel()))
        {
            load();
        }
    }

    inline bool FinishPreparation()
    {
        using namespace detail;
        if (!state.preload) return true;
        if (!state.preload->completed.load(std::memory_order_acquire)) return false;
        load(); // adopt the hidden rig on the main thread before publishing the world
        return true; // a missing optional model must not prevent opening a world
    }

    inline void Stop()
    {
        using namespace detail;
        cancel_preload();
        if (state.root && World::EntityExists(state.root) && state.animator)
        {
            state.animator->ClearLimbIk();
            state.animator->ClearLookAtTarget();
            state.animator->SetProceduralEyesEnabled(false);
            state.animator->SetStrandHairEnabled(false);
            state.animator->SetFootIkEnabled(false);
            state.animator->SetMinSkinInterval(1u);
            state.animator->SetClothExposure(1.0f);
            show_body(false);
            state.animator->Stop();
        }
        state.started    = false;
        state.clip.clear();
        state.mode.clear();
        state.last_gear  = -1;
        state.shift_hold = 0.0f;
        state.shift      = 0.0f;
    }

    inline void Clear()
    {
        using namespace detail;
        cancel_preload();
        state = {};
    }

    inline void Tick(float dt)
    {
        using namespace detail;

        if (World::IsLoadingFromFile())
        {
            return;
        }
        if (!Engine::IsFlagSet(EngineMode::Playing))
        {
            if (state.started)
            {
                Stop();
            }
            return;
        }
        if (state.started && (Engine::IsFlagSet(EngineMode::Paused) || state.photo))
        {
            TickPhoto();
            if (Engine::IsFlagSet(EngineMode::Paused))
            {
                return;
            }
            state.photo = false;
        }

        // An external shot must not move the character to the lens or hide the first-person body.
        Camera* camera        = World::GetGameplayCamera();
        Entity* camera_entity = camera ? camera->GetEntity() : nullptr;
        if (!camera || !camera_entity)
        {
            hide_session();
            return;
        }

        Car* car                  = get_occupied_car();
        Entity* seat              = car ? car->GetDriverAnchor("seat") : nullptr;
        const bool spectating_car = !car && (Car::GetViewed() != nullptr || Car::IsCameraControlled(camera_entity));
        const bool on_foot_active = !car && !spectating_car && is_player_camera(camera);
        const bool in_car_active  = car != nullptr && seat != nullptr;

        if (!on_foot_active && !in_car_active)
        {
            hide_session();
            return;
        }

        if (!state.started)
        {
            start_session();
        }
        if (!state.root || !state.animator || !World::EntityExists(state.root))
        {
            return;
        }

        // A close camera outside the car also sees the driver's face.
        // Hysteresis keeps the groom stable when the camera crosses the cutoff.
        const bool external = World::GetActiveCameraOverride() != nullptr;
        const bool visible_in_car = in_car_active && (external || car->GetView() != CarView::Interior);
        Camera* view = World::GetCamera();
        const float range = state.animator->GetStrandHairEnabled() ? 3.5f : 3.0f;
        bool close_driver = visible_in_car && view && view->GetEntity() &&
            (view->GetEntity()->GetPosition() - seat->GetPosition()).LengthSquared() < range * range;
        if (close_driver)
        {
            // A bonnet or bumper camera is just as close but looks away from him. The frustum
            // still belongs to the previous view on a cut, so the head has to stay in frame.
            const math::Vector3 head = state.root->GetPosition() + state.root->GetRotation() * state.animator->GetJointPosition("head");
            const math::Vector3 reach = math::Vector3::One * (state.animator->GetStrandHairEnabled() ? 0.6f : 0.3f);
            const bool in_frame = view->IsInViewFrustum(math::BoundingBox(head - reach, head + reach));
            state.face_in_view = in_frame ? state.face_in_view + dt : 0.0f;
            close_driver = state.face_in_view > 0.1f;
        }
        else
        {
            state.face_in_view = 0.0f;
        }
        const bool portrait = World::GetCameraFocusDistance() > 0.0f ||
            (on_foot_active && external) || close_driver;
        state.animator->SetProceduralEyesEnabled(portrait);
        state.animator->SetStrandHairEnabled(portrait);
        if (in_car_active)
        {
            tick_in_car(car, seat, camera_entity, dt);
        }
        else
        {
            tick_on_foot(camera_entity, dt);
        }
        // Seat motion and head lean move the root even when the local pose was reused.
        state.animator->FinalizePlacement();
    }
}
