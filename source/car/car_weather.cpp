/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "car_physics.h"
#include "car_simulation.h"
#include "car_surface_effects.h"
#include "car_presets.h"
#include "car_weather.h"
#include "car_replay_effects.h"
#include "car_rain.h"
#include "car_dirt.h"
#include "car_lens.h"
#include "car.h"
#include "../world/environment/weather.h"
#include "../world/world.h"
#include "../world/world_systems.h"
#include "../world/entity.h"
#include "../world/components/physics.h"
#include "../world/components/camera.h"
#include "../world/components/particle_system.h"
#include "../rendering/renderer.h"
#include "../commands/console/console_commands.h"
using namespace std;
using namespace spartan::math;
namespace spartan
{
    namespace
    {
        Entity* drop_vehicle       = nullptr;
        Entity* drop_wetness_owner = nullptr;
        float drop_wetness         = 0.0f;
        Quaternion drop_rotation   = Quaternion::Identity;
        Vector3 drop_velocity_last = Vector3::Zero; // world, m/s
        Vector3 drop_acceleration  = Vector3::Zero; // world, m/s^2
        constexpr float acceleration_smoothing = 0.03f;
        uint64_t wash_owner = 0;
        Vector4 wash_film;

        TConsoleVar<float> cvar_headwind("car.dirt_airspeed", 0.0f, "m/s of headwind on the car, to watch the air scour the dirt and push the rain over the paint without driving");

        // the camera the lens belongs to, its motion measured from its own path so the swing through a corner reaches the drops
        bool lens_tracking         = false;
        Vector3 lens_position_last = Vector3::Zero;
        Vector3 lens_velocity      = Vector3::Zero; // world, m/s
        Vector3 lens_acceleration  = Vector3::Zero; // world, m/s^2
        constexpr float lens_speed_cut = 150.0f;    // m/s, faster than this the camera was cut, not moved

        // A take drives the visible wheel hierarchy while the simulation stays parked.
        // Keep only entity ids across frames so a seek or a recast can retire its emitters.
        struct ReplayCar
        {
            uint64_t id = 0;
            uint64_t mist[2] = {};
            Vector3 velocity = Vector3::Zero;
            float radius = 0.0f;
            float step = 0.0f;
            float recorded_film = -1.0f;
            bool submitted = false;
        };
        vector<ReplayCar> replay;
        bool replay_lens = false;

        // The same water under the rear tyres drives both the visible plume and lens impacts.
        float tick_mist(ReplayCar& car, Entity* root, bool nearby)
        {
            Physics* physics = root->GetComponent<Physics>();
            const Vector3 up = root->GetUp();
            const Vector3 travel = car.velocity - up * car.velocity.Dot(up);
            const float speed = travel.Length();
            const float lift = clamp((speed - 2.0f) / water_drops::spray_speed_full, 0.0f, 1.0f);
            float water = 0.0f;
            for (int i = 0; i < 2; ++i)
            {
                Entity* source = car.mist[i] ? World::GetEntityById(car.mist[i]) : nullptr;
                ParticleSystem* p = source ? source->GetComponent<ParticleSystem>() : nullptr;
                if (p)
                {
                    p->SetPlaybackMotion(car.step, car.velocity);
                    p->SetEmissionRate(0.0f);
                }
                if (!nearby || !physics || lift <= 0.0f || car.step <= 0.0f)
                    continue;
                const WheelIndex index = i == 0 ? WheelIndex::RearLeft : WheelIndex::RearRight;
                Entity* wheel = CarPhysics::Get(*physics).GetWheelEntity(index);
                if (!wheel)
                    continue;
                const Vector3 patch = wheel->GetPosition() - up * car.radius;
                const float depth = Weather::GetWaterDepth(patch, false);
                const float film = clamp(depth / water_drops::road_film_depth, 0.0f, 1.0f);
                water += film * 0.5f;
                if (film <= 0.0f)
                    continue;
                if (!p)
                {
                    p = CarSurfaceEffects::CreateMist(root, car.mist[i]);
                    p->SetPlaybackMotion(car.step, car.velocity);
                }
                const Vector3 rear = -travel / speed;
                const Vector3 side = i == 0 ? root->GetLeft() : root->GetRight();
                const Vector3 launch = rear * min(8.0f, speed * 0.18f) +
                    up * (1.1f + 2.5f * lift) + side * (0.8f + 1.9f * lift);
                p->GetEntity()->SetPosition(patch + up * (car.radius * 0.42f) + rear * (car.radius * 0.82f));
                p->SetEmissionDirection(launch.Normalized());
                p->SetStartSpeed(launch.Length());
                p->SetEndSize(1.05f + 0.95f * lift);
                p->SetEmissionRate(min(300.0f, speed * 8.0f) * lift * sqrtf(film));
            }
            return water;
        }

        void tick_lens(Car* viewed, float delta_time)
        {
            Camera* camera      = World::GetCamera();
            const CarView view  = viewed ? viewed->GetCurrentView() : CarView::Wheel;
            bool outside        = viewed && viewed->IsViewed() && (view == CarView::Chase || view == CarView::Hood);
            const float amount  = cvar_lens_rain.GetValue();
            const Vector3 position = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
            Vector3 initial_velocity = Vector3::Zero;
            float spray = 0.0f;
            if (!replay.empty())
            {
                // The shot camera can follow any rival. Sample every wake it crosses,
                // including a lateral pass, without wetting an interior or aerial shot.
                float nearest = 14.0f;
                outside = false;
                for (ReplayCar& car : replay)
                {
                    car.submitted = false;
                    Entity* root = World::GetEntityById(car.id);
                    if (!root)
                        continue;
                    const Vector3 offset = position - root->GetPosition();
                    const float distance = offset.Length();
                    // Older race takes only had poses. New takes already play all
                    // three spray emitters and carry the film measured at contact.
                    const float water = car.recorded_film >= 0.0f ? car.recorded_film : tick_mist(car, root, camera && distance < 100.0f);
                    const Vector3 local = root->GetRotation().Inverse() * offset;
                    if (distance < nearest)
                    {
                        nearest = distance;
                        outside = local.y < 4.0f && (abs(local.x) > 1.0f || abs(local.z) > 1.7f || local.y > 1.5f);
                        initial_velocity = car.velocity;
                        delta_time = car.step;
                    }
                    if (local.z < -1.5f && distance < 14.0f && water > 0.0f)
                    {
                        const float lateral = abs(local.x) / (1.5f - local.z * 0.24f);
                        const float height = clamp(3.4f - local.y, 0.0f, 1.0f);
                        const float wake = clamp(1.0f - lateral * lateral, 0.0f, 1.0f) * height;
                        spray += wake * water_drops::spray_flux(water, car.velocity.Length(), distance, 4);
                    }
                }
            }
            else if (outside)
            {
                Entity* root = viewed->GetRootEntity();
                Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
                initial_velocity = physics ? physics->GetLinearVelocity() : Vector3::Zero;
                const Vector3 behind = position - (root ? root->GetPosition() : position);
                if (view == CarView::Chase && physics && behind.Dot(initial_velocity) < 0.0f)
                {
                    // The lens crosses the wake of each loaded tyre. Global wetness alone
                    // would miss authored pools and keep spraying under cover and in flight.
                    auto* sim = CarPhysics::Get(*physics).GetVehicleSimulation();
                    if (sim && CarPhysics::Get(*physics).IsVehicleSimulationActive())
                    {
                        for (int i = 0; i < car::wheel_count; ++i)
                        {
                            const auto& wheel = sim->get_wheel_state(i);
                            const float film = min(2.0f, CarSurfaceEffects::SprayDepth(wheel) / water_drops::road_film_depth);
                            spray += water_drops::spray_flux(film, initial_velocity.Length(), behind.Length(), 1);
                        }
                    }
                }
            }
            if (!camera || !outside || amount <= 0.0f)
            {
                CarLens::Clear();
                lens_tracking = false;
                return;
            }

            Entity* entity = camera->GetEntity();
            if (!lens_tracking)
            {
                lens_position_last = position;
                lens_velocity      = initial_velocity;
                lens_acceleration  = Vector3::Zero;
                lens_tracking      = true;
            }
            else if (delta_time > 0.0f)
            {
                const Vector3 velocity = (position - lens_position_last) / delta_time;
                if (velocity.Length() < lens_speed_cut)
                {
                    const Vector3 smoothed = Vector3::Lerp(lens_velocity, velocity, min(1.0f, delta_time / 0.05f));
                    lens_acceleration      = Vector3::Lerp(lens_acceleration, (smoothed - lens_velocity) / delta_time, min(1.0f, delta_time / acceleration_smoothing));
                    lens_velocity          = smoothed;
                }
                else if (!replay.empty())
                {
                    lens_velocity = initial_velocity;
                    lens_acceleration = Vector3::Zero;
                    CarLens::Clear();
                }
                lens_position_last = position;
            }

            const Quaternion to_lens = entity->GetRotation().Inverse();
            CarRain::Conditions conditions;
            conditions.velocity     = to_lens * lens_velocity;
            conditions.acceleration = to_lens * lens_acceleration;
            conditions.gravity      = to_lens * Vector3(0.0f, -9.81f, 0.0f);
            conditions.wind         = to_lens * World::GetWind();
            conditions.rain         = Weather::GetRain();
            conditions.exposure     = Weather::GetExposure(position);

            CarLens::Tick(conditions, spray, camera->GetAspectRatio(), amount, delta_time);
        }
    }

    void SubmitReplayCarWeather(Car* car, const Vector3& velocity, float delta_time, float recorded_film)
    {
        if (!car || !car->GetRootEntity() || !car->GetDefinition())
            return;
        const uint64_t id = car->GetRootEntity()->GetObjectId();
        auto it = find_if(replay.begin(), replay.end(), [id](const ReplayCar& r) { return r.id == id; });
        ReplayCar& r = it == replay.end() ? replay.emplace_back() : *it;
        r.id = id;
        r.velocity = velocity;
        r.recorded_film = recorded_film;
        r.radius = car->GetDefinition()->performance.rear_wheel_radius;
        r.step = clamp(delta_time, 0.0f, 0.1f);
        r.submitted = true;
    }

    void ResetReplayLens()
    {
        if (!replay.empty() || replay_lens)
        {
            lens_tracking = false;
            CarLens::Clear();
        }
    }

    void TickCarWeather(float delta_time)
    {
        erase_if(replay, [](const ReplayCar& car)
        {
            if (car.submitted && World::GetEntityById(car.id))
                return false;
            for (uint64_t id : car.mist)
            {
                if (Entity* source = id ? World::GetEntityById(id) : nullptr)
                {
                    source->SetActive(false);
                    World::RemoveEntity(source);
                }
            }
            return true;
        });
        const bool playing_take = !replay.empty();
        if (replay_lens != playing_take)
        {
            ResetReplayLens();
            replay_lens = playing_take;
        }
        delta_time = clamp(delta_time, 0.0f, 0.1f);
        const float wetness = Weather::GetWetness();
        const float rain = Weather::GetRain();
        // the water on the car lives on the car's clock, it holds still while the game is paused
        // photo mode picks its own weather, so the car keeps gathering its rain
        const bool photo = world_systems::GetConfig().photo.open;
        if (Engine::IsFlagSet(EngineMode::Paused) && !photo)
        {
            delta_time = 0.0f;
        }

        drop_vehicle = nullptr;

        // the water and the dirt stay on the car the player last drove, stepping out does not dry or wash it
        // Keep the same receiver lifetime in dry weather, including the exterior wear and sediment atlas.
        Car* occupied = nullptr;
        Car* previous = nullptr;
        for (Car* car : Car::GetAll())
        {
            if (!car)
                continue;

            if (car->IsViewed())
            {
                occupied = car;
                break;
            }

            if (drop_wetness_owner && car->GetRootEntity() == drop_wetness_owner)
            {
                previous = car;
            }
        }
        if (!occupied)
        {
            occupied = previous;
        }
        tick_lens(occupied, delta_time);

        Entity* root                = occupied ? occupied->GetRootEntity() : nullptr;
        Physics* physics            = root ? root->GetComponent<Physics>() : nullptr;
        car::Simulation* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!simulation)
        {
            CarRain::Tick(nullptr, CarRain::Conditions(), delta_time);
            return;
        }

        // the car carries its water, it stays wet driving under a roof and dries over minutes, faster in the airflow
        const Quaternion to_car       = root->GetRotation().Inverse();
        const Vector3 velocity_world  = physics->GetLinearVelocity();
        const Vector3 velocity        = to_car * velocity_world;
        const float airspeed          = velocity.Length();
        const float exposure          = Weather::GetExposure(root->GetPosition() + Vector3(0.0f, 1.5f, 0.0f));
        const float soak              = rain * exposure;
        if (root != drop_wetness_owner)
        {
            drop_wetness_owner = root;
            drop_wetness       = wetness * exposure;
            drop_velocity_last = velocity_world;
            drop_acceleration  = Vector3::Zero;
        }

        // the photo's weather soaks or dries the car at once, and the car leaves with the water it came with
        static bool photo_water     = false;
        static float photo_wetness  = 0.0f;
        if (photo || photo_water)
        {
            if (!photo_water)
            {
                photo_wetness = drop_wetness;
            }
            const float target = photo ? wetness * exposure : photo_wetness;
            if (target <= 0.0f && drop_wetness > 0.0f)
            {
                CarRain::Dry();
            }
            drop_wetness = target;
            photo_water  = photo;
        }

        // measured from the body's own velocity, so braking, cornering, bumps and crashes all reach the water
        if (delta_time > 0.0f)
        {
            const Vector3 acceleration = (velocity_world - drop_velocity_last) / delta_time;
            drop_acceleration          = Vector3::Lerp(drop_acceleration, acceleration, min(1.0f, delta_time / acceleration_smoothing));
            drop_velocity_last         = velocity_world;
        }

        if (soak > 0.0f)
        {
            drop_wetness = min(1.0f, drop_wetness + delta_time * (0.02f + 0.13f * rain) * soak);
        }
        else
        {
            drop_wetness = max(0.0f, drop_wetness - delta_time * (1.0f + airspeed / 15.0f) / 150.0f);
        }

        drop_vehicle  = root;
        drop_rotation = root->GetRotation();

        CarRain::Conditions conditions;
        conditions.velocity     = velocity;
        conditions.acceleration = to_car * drop_acceleration;
        conditions.gravity      = to_car * Vector3(0.0f, -9.81f, 0.0f);
        conditions.wind         = to_car * World::GetWind() - Vector3::Forward * cvar_headwind.GetValue();
        conditions.rain         = rain;
        conditions.exposure     = exposure;
        CarRain::Tick(occupied, conditions, delta_time);
    }

    // Submitted afresh by the wash animation each frame. Never write soap or
    // water into the car's accumulated dirt, damage or rain droplets.
    void SetCarWashFilm(float foam, float wet, float edge, int mode)
    {
        wash_owner = 0;
        if (mode < 1 || mode > 5 || !std::isfinite(foam) || !std::isfinite(wet) || !std::isfinite(edge))
            return;

        Car* car = Car::GetPlayerCar();
        if (Entity* root = car ? car->GetRootEntity() : nullptr)
        {
            wash_owner = root->GetObjectId();
            wash_film = Vector4(clamp(foam, 0.0f, 1.0f), clamp(wet, 0.0f, 1.0f), edge, static_cast<float>(mode));
        }
    }

    void ResetCarRain()
    {
        drop_wetness = 0.0f;
        lens_tracking = false;
        CarLens::Clear();
        CarRain::Dry();
    }

    void ClearCarWeather()
    {
        ResetCarReplayEffects();
        wash_owner = 0;
        replay.clear();
        replay_lens = false;
        drop_vehicle = nullptr;
        drop_wetness_owner = nullptr;
        drop_wetness = 0.0f;
        drop_rotation = Quaternion::Identity;
        drop_velocity_last = drop_acceleration = Vector3::Zero;
        lens_tracking = false;
        CarLens::Clear();
        CarRain::Clear();
        CarDirt::Release();
    }

    void FillCarWeather(SurfaceWater& water)
    {
        if (drop_vehicle)
        {
            water.entity_id = drop_vehicle->GetObjectId();
            water.body_id = CarRain::GetBakedBodyId();
            water.origin = drop_vehicle->GetPosition();
            water.wetness = drop_wetness;
            if (wash_owner && wash_owner == water.entity_id)
                water.wash_film = wash_film;
        }
        wash_owner = 0;
        for (uint32_t i = 0; i < 3; ++i)
            water.axes[i] = drop_rotation * (i == 0 ? Vector3::Right : (i == 1 ? Vector3::Up : Vector3::Forward));
    }
}
