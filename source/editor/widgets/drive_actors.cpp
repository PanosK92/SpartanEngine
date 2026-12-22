/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "drive_actors.h"
#include "car/car.h"
#include "car/car_physics.h"
#include "car/car_presets.h"
#include "car/car_weather.h"
#include "world/components/physics.h"
#include "world/components/render.h"
#include "world/entity.h"
#include "world/world.h"
#include <type_traits>

namespace drive_actors
{
    using namespace spartan;
    using namespace spartan::math;
    using race_take::Pose;

    namespace
    {
        constexpr size_t max_tracks = 512;
        constexpr size_t max_bytes = 192 * 1024 * 1024;
        constexpr float radius = 200.0f;

        bool valid_rotation(const Quaternion& q)
        {
            return q.LengthSquared() > 0.9f && q.LengthSquared() < 1.1f;
        }

        bool valid_pose(const Pose& pose)
        {
            return pose.position.IsFinite() && valid_rotation(pose.rotation);
        }

        void set_pose(Entity* entity, const Pose& a, const Pose& b, float t)
        {
            entity->SetPositionAndRotation(Vector3::Lerp(a.position, b.position, t), Quaternion::Lerp(a.rotation, b.rotation, t));
        }

        // A prefab's parent carries its authored ID across world reloads.
        uint64_t car_id(Entity* root)
        {
            return root->GetParent() ? root->GetParent()->GetObjectId() : root->GetObjectId();
        }

        bool recordable(Car* car, Car* player)
        {
            return car && car != player && car->IsDrivable() && car->GetDefinition() && !car->GetDefinition()->file_path.empty() &&
                   car->GetRootEntity() && car->GetRootEntity()->GetComponent<Physics>();
        }

        bool is_prop(Entity* entity)
        {
            for (Entity* part = entity; part; part = part->GetParent())
                if (part->HasTag("car")) return false;
            return true;
        }

        void show_renders(const std::vector<uint64_t>& ids, bool visible)
        {
            for (uint64_t id : ids)
                if (Entity* part = World::GetEntityById(id))
                    if (Render* render = part->GetComponent<Render>(); render && render->IsRenderActive() != visible)
                        render->SetRenderActive(visible);
        }
    }

    void Actors::CarPose::Read(Car* car)
    {
        lamps = {car->GetHeadlightLevel(), car->GetRearLampLevel(), car->GetStopLamp()};
        if (Entity* shell = car->GetBodyEntity())
        {
            body = shell->GetRotationLocal();
            if (Entity* blink = shell->GetChildByName("traffic_indicator"); blink && blink->IsActive())
                indicator = blink->GetScaleLocal().x < 0 ? -1 : 1;
        }

        auto& vehicle = CarPhysics::Get(*car->GetRootEntity()->GetComponent<Physics>());
        for (int i = 0; i < 4; ++i)
        {
            Entity* wheel = vehicle.GetWheelEntity(static_cast<WheelIndex>(i));
            if (!wheel) continue;
            wheels[i] = {wheel->GetPosition(), wheel->GetRotation()};
            if (Entity* caliper = wheel->GetChildByName("brake_caliper"))
                calipers[i] = caliper->GetRotation();
            // Read the actual angular velocity even if a rim rotated over half a turn between samples.
            Render* render = wheel->GetComponent<Render>();
            for (uint32_t j = 0; (!render || !render->HasMotionBlurAngularVelocity()) && j < wheel->GetChildrenCount(); ++j)
                if (Entity* part = wheel->GetChildByIndex(j)) render = part->GetComponent<Render>();
            if (render && render->HasMotionBlurAngularVelocity()) spin[i] = render->GetMotionBlurAngularVelocity();
        }
    }

    void Actors::CarPose::Apply(Car* car, const CarPose& next, float t, float rate) const
    {
        if (Entity* shell = car->GetBodyEntity())
        {
            shell->SetRotationLocal(Quaternion::Lerp(body, next.body, t));
            if (Entity* blink = shell->GetChildByName("traffic_indicator"))
            {
                if (indicator) blink->SetScaleLocal(Vector3(static_cast<float>(indicator), 1, 1));
                blink->SetActive(indicator != 0);
            }
        }
        auto& vehicle = CarPhysics::Get(*car->GetRootEntity()->GetComponent<Physics>());
        for (int i = 0; i < 4; ++i)
        {
            Entity* wheel = vehicle.GetWheelEntity(static_cast<WheelIndex>(i));
            if (!wheel) continue;
            set_pose(wheel, wheels[i], next.wheels[i], t);
            if (Entity* caliper = wheel->GetChildByName("brake_caliper"))
                caliper->SetRotation(Quaternion::Lerp(calipers[i], next.calipers[i], t));
            vehicle.SetWheelMotionBlur(i, Vector3::Lerp(spin[i], next.spin[i], t) * rate);
        }
        vehicle.RefreshTireBounds();
        const Vector3 levels = Vector3::Lerp(lamps, next.lamps, t);
        car->SetReplayLamps(levels.x, levels.y, levels.z);
    }

    bool Actors::CarPose::Valid() const
    {
        for (int i = 0; i < 4; ++i)
            if (!valid_pose(wheels[i]) || !valid_rotation(calipers[i]) || !spin[i].IsFinite()) return false;
        return valid_rotation(body) && lamps.IsFinite() && indicator >= -1 && indicator <= 1;
    }

    void Actors::Capture(Car* player, float time)
    {
        if (full) return;
        const Vector3 focus = player->GetRootEntity()->GetPosition();
        auto record = [&](Entity* entity, Car* car)
        {
            if (!entity->GetActive() || Vector3::DistanceSquared(entity->GetPosition(), focus) > radius * radius) return;
            const uint64_t id = car ? car_id(entity) : entity->GetObjectId();
            auto it = indices.find(id);
            if (it == indices.end())
            {
                if (tracks.size() == max_tracks) { full = true; return; }
                it = indices.emplace(id, tracks.size()).first;
                tracks.push_back({id, entity->GetObjectName(), car ? car->GetDefinition()->file_path : ""});
            }
            Track& track = tracks[it->second];
            if ((car != nullptr) != !track.model.empty() || (!track.keys.empty() && track.keys.back().time >= time)) return;
            const Pose pose{entity->GetPosition(), entity->GetRotation()};
            // Preserve both ends of a sleeping prop's hold, so it starts moving at the impact.
            if (!car && track.keys.size() >= 2)
            {
                auto same = [&](const Key& key)
                {
                    return key.visible && key.root.position == pose.position && key.root.rotation == pose.rotation;
                };
                if (same(track.keys.back()) && same(track.keys[track.keys.size() - 2]))
                {
                    track.keys.back().time = time;
                    return;
                }
            }
            track.keys.push_back({time, pose, 1});
            bytes += sizeof(Key);
            if (car)
            {
                track.cars.emplace_back().Read(car);
                bytes += sizeof(CarPose);
            }
        };

        for (Car* car : Car::GetAll())
            if (recordable(car, player)) record(car->GetRootEntity(), car);
        std::vector<Entity*> props;
        Physics::GetDynamicEntities(props);
        for (Entity* entity : props) if (is_prop(entity)) record(entity, nullptr);

        // Insert one visibility edge for a disappearing actor. Seeking across it is a cut.
        for (Track& track : tracks)
        {
            if (!track.keys.back().visible || track.keys.back().time == time) continue;
            track.keys.push_back({time, {}, 0});
            bytes += sizeof(Key);
            if (!track.cars.empty())
            {
                track.cars.emplace_back();
                bytes += sizeof(CarPose);
            }
        }
        // Always leave capacity to finish an entire capture tick.
        if (bytes + max_tracks * (sizeof(Key) + sizeof(CarPose)) > max_bytes) full = true;
    }

    void Actors::Begin(Car* player)
    {
        End();
        missing = tracks.size();
        std::vector<bool> matched(tracks.size());
        auto bind = [&](Entity* entity, Car* car)
        {
            const uint64_t id = car ? car_id(entity) : entity->GetObjectId();
            size_t index = 0;
            for (; index < tracks.size(); ++index)
            {
                const auto& track = tracks[index];
                if (matched[index] || track.name != entity->GetObjectName()) continue;
                if (car ? track.model != car->GetDefinition()->file_path : !track.model.empty()) continue;
                // The pool assigns a fixed name, model and paint to each slot on every load.
                if (track.id == id || (car && (track.name.starts_with("traffic_car_") || track.name.starts_with("race_rival_")))) break;
            }
            // Suppress unrelated live traffic in the paused world, including slots which
            // had not spawned yet when the recording was made.
            if (index == tracks.size() && !car) return;
            Binding& live = bindings.emplace_back();
            live.id = entity->GetObjectId();
            live.track = index;
            if (index == tracks.size())
            {
                entity->SetActive(false);
                return;
            }
            matched[index] = true;
            --missing;
            live.root = {entity->GetPosition(), entity->GetRotation()};
            if (car)
            {
                live.car.Read(car);
            }
            else
            {
                // Changing active state on a rigid prop removes its physics actor from
                // the scene. Hide just its draws while the live body stays untouched.
                std::vector<Entity*> parts{entity};
                entity->GetDescendants(&parts);
                for (Entity* part : parts)
                    if (Render* render = part->GetComponent<Render>(); render && render->IsRenderActive())
                        live.renders.push_back(part->GetObjectId());
            }
        };
        for (Car* car : Car::GetAll())
            if (recordable(car, player) && car->GetRootEntity()->GetActive()) bind(car->GetRootEntity(), car);
        std::vector<Entity*> props;
        Physics::GetDynamicEntities(props);
        for (Entity* entity : props) if (is_prop(entity)) bind(entity, nullptr);
    }

    void Actors::Apply(float time, float rate, float dt)
    {
        for (const Binding& live : bindings)
        {
            if (live.track == tracks.size()) continue;
            Entity* entity = World::GetEntityById(live.id);
            if (!entity) continue;
            const Track& track = tracks[live.track];
            const auto& keys = track.keys;
            const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](float t, const Key& key) { return t < key.time; });
            const bool visible = next != keys.begin() && (next - 1)->visible;
            if (track.cars.empty()) show_renders(live.renders, visible);
            else entity->SetActive(visible);
            if (!visible) continue;

            const Key& a = *(next - 1);
            // A pool slot may be reused on a different road. Never interpolate the teleport.
            const bool blend = next != keys.end() && next->visible && Vector3::DistanceSquared(a.root.position, next->root.position) < 400.0f;
            const Key& b = blend ? *next : a;
            const float t = blend ? (time - a.time) / (b.time - a.time) : 0;
            set_pose(entity, a.root, b.root, t);
            if (track.cars.empty()) continue;
            Physics* physics = entity->GetComponent<Physics>();
            Car* car = physics ? CarPhysics::Get(*physics).GetCar() : nullptr;
            if (!car) continue;
            const size_t i = static_cast<size_t>(next - keys.begin() - 1);
            track.cars[i].Apply(car, track.cars[blend ? i + 1 : i], t, rate);
            const Vector3 velocity = blend ? (b.root.position - a.root.position) * (rate / (b.time - a.time)) : Vector3::Zero;
            SubmitReplayCarWeather(car, velocity, dt);
        }
    }

    void Actors::End()
    {
        for (const Binding& live : bindings)
        {
            Entity* entity = World::GetEntityById(live.id);
            if (!entity) continue;
            if (live.track == tracks.size())
            {
                entity->SetActive(true);
                continue;
            }
            entity->SetPositionAndRotation(live.root.position, live.root.rotation);
            if (tracks[live.track].cars.empty())
                show_renders(live.renders, true);
            else
            {
                entity->SetActive(true);
                Physics* physics = entity->GetComponent<Physics>();
                if (Car* car = physics ? CarPhysics::Get(*physics).GetCar() : nullptr)
                    live.car.Apply(car, live.car, 0, 1);
            }
        }
        bindings.clear();
        missing = 0;
    }

    bool Actors::Save(std::ostream& stream) const
    {
        // Fixed-width, pointer-free binary blocks. Guard the disk layout against padding changes.
        static_assert(std::is_trivially_copyable_v<Key> && sizeof(Key) == 36);
        static_assert(std::is_trivially_copyable_v<CarPose> && sizeof(CarPose) == 256);
        stream << tracks.size() << '\n';
        for (const Track& track : tracks)
        {
            if (track.name.size() >= 1024 || track.model.size() >= 1024 ||
                track.name.find_first_of("\r\n") != std::string::npos || track.model.find_first_of("\r\n") != std::string::npos)
                return false;
            stream << track.id << ' ' << track.keys.size() << '\n' << track.name << '\n' << track.model << '\n';
            stream.write(reinterpret_cast<const char*>(track.keys.data()), track.keys.size() * sizeof(Key));
            if (!track.cars.empty())
                stream.write(reinterpret_cast<const char*>(track.cars.data()), track.cars.size() * sizeof(CarPose));
        }
        return stream.good();
    }

    bool Actors::Load(std::istream& stream, float duration)
    {
        Actors loaded;
        size_t count;
        if (!(stream >> count) || stream.get() != '\n' || count > max_tracks) return false;
        for (size_t i = 0; i < count; ++i)
        {
            Track& track = loaded.tracks.emplace_back();
            char name[1024], model[1024];
            size_t samples;
            if (!(stream >> track.id >> samples) || stream.get() != '\n' || !samples || samples > race_take::Take::limit ||
                !stream.getline(name, sizeof(name)) || !stream.getline(model, sizeof(model)) ||
                !loaded.indices.emplace(track.id, i).second) return false;
            track.name = name;
            track.model = model;
            loaded.bytes += samples * (sizeof(Key) + (track.model.empty() ? 0 : sizeof(CarPose)));
            if (loaded.bytes > max_bytes) return false;
            track.keys.resize(samples);
            if (!stream.read(reinterpret_cast<char*>(track.keys.data()), samples * sizeof(Key))) return false;
            float last = -1;
            for (const Key& key : track.keys)
            {
                if (!(key.time >= 0 && key.time > last && key.time <= duration) || key.visible > 1 || !valid_pose(key.root))
                    return false;
                last = key.time;
            }
            if (!track.model.empty())
            {
                track.cars.resize(samples);
                if (!stream.read(reinterpret_cast<char*>(track.cars.data()), samples * sizeof(CarPose))) return false;
                for (const auto& car : track.cars) if (!car.Valid()) return false;
            }
        }
        *this = std::move(loaded);
        return true;
    }
}
