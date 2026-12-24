/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "weather.h"
#include "../world.h"
#include "../world_systems.h"
#include "../entity.h"
#include "rain_sound_synthesis.h"
#include "environment.h"
#include "../components/camera.h"
#include "../components/audio_source.h"
#include "../components/particle_system.h"
#include "../../physics/physics_world.h"
#include "../../profiling/profiler.h"
#include "../../core/engine.h"
#include "../../car/water_drops.h"
#include <array>
#include <vector>
#include <mutex>
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr uint32_t resolution   = Weather::occlusion_resolution;
        constexpr uint32_t cell_count   = resolution * resolution;
        constexpr float cell_size       = Weather::occlusion_cell_size;
        constexpr float height_exposed  = -1.0e5f; // nothing above, open sky
        constexpr uint32_t ray_budget   = 512;     // per frame for cells that just scrolled into the window
        constexpr uint32_t ray_refresh  = 96;      // per frame for re-tracing known cells, a full pass takes cell_count / ray_refresh frames
        constexpr float ray_headroom    = 150.0f;  // rays start this far above the camera so roofs over it are found
        constexpr float ray_length      = 600.0f;

        // particles, the drops are born in a slab above and around the camera and fall at terminal speed
        // the pool caps the count, so the slab is kept close to the camera where the drops are seen, which packs them denser
        constexpr float drops_per_second   = 48000.0f;
        constexpr uint32_t drops_max       = 80000; // the shared particle pool holds 100000, the rest stays for smoke and sparks
        constexpr float drops_lifetime     = 2.2f;
        constexpr float drops_radius       = 13.0f;
        constexpr float drops_height       = 7.0f;  // slab centre above the camera
        constexpr float drops_lead_seconds = 0.8f;  // born where the camera is heading so a moving camera still drives into rain

        struct occlusion_grid
        {
            array<float, cell_count> heights;
            array<int32_t, cell_count> cell_x;
            array<int32_t, cell_count> cell_z;
            array<uint8_t, cell_count> traced;
            int32_t origin_x        = 0;
            int32_t origin_z        = 0;
            uint32_t refresh_cursor = 0;
            bool initialized        = false;
        };

        occlusion_grid grid;
        vector<pair<float, uint32_t>> pending;

        float rain          = 0.0f;
        float wetness       = 0.0f;
        float puddles       = 0.0f;
        float shelter       = 0.0f;
        bool shelter_requested = false;
        bool shelter_active    = false;
        bool initialized = false;
        Vector3 camera_last = Vector3::Zero;
        Vector3 camera_velocity = Vector3::Zero;
        bool camera_has_last = false;
        uint64_t rain_entity_id  = 0;
        uint64_t sound_entity_id = 0;
        once_flag sound_once;

        constexpr float acceleration_smoothing = 0.03f; // seconds, keeps suspension chatter out while a crash still lands in full


        int32_t wrap(int32_t value)
        {
            return value & static_cast<int32_t>(resolution - 1);
        }

        void grid_reset()
        {
            grid.heights.fill(height_exposed);
            grid.cell_x.fill(INT32_MIN);
            grid.cell_z.fill(INT32_MIN);
            grid.traced.fill(0);
            grid.refresh_cursor = 0;
            grid.initialized    = true;
        }

        // 1 under open sky, 0 below the topmost static surface, mirrors rain_exposure_at() in common_rain.hlsl for flat ground
        float grid_exposure(const Vector3& position)
        {
            if (!grid.initialized)
                return 1.0f;

            const int32_t cell_x = static_cast<int32_t>(floorf(position.x / cell_size));
            const int32_t cell_z = static_cast<int32_t>(floorf(position.z / cell_size));
            const uint32_t slot  = static_cast<uint32_t>(wrap(cell_z)) * resolution + static_cast<uint32_t>(wrap(cell_x));
            if (grid.cell_x[slot] != cell_x || grid.cell_z[slot] != cell_z)
                return 1.0f;

            const float tolerance = 0.12f;
            return clamp((position.y - grid.heights[slot] + 2.0f * tolerance) / tolerance, 0.0f, 1.0f);
        }

        // c++ mirrors of road_hash(), road_noise() and puddle_basin() so physics finds water exactly where it is drawn
        float fract(float value)
        {
            return value - floorf(value);
        }

        float puddle_hash(float x, float y)
        {
            float qx = fract(x * 0.1031f);
            float qy = fract(y * 0.1030f);
            float qz = fract(x * 0.0973f);
            const float d = qx * (qy + 33.33f) + qy * (qz + 33.33f) + qz * (qx + 33.33f);
            qx += d;
            qy += d;
            qz += d;
            return fract((qx + qy) * qz);
        }

        float puddle_noise(float x, float y)
        {
            const float ix = floorf(x);
            const float iy = floorf(y);
            float fx = x - ix;
            float fy = y - iy;
            fx = fx * fx * (3.0f - 2.0f * fx);
            fy = fy * fy * (3.0f - 2.0f * fy);
            // road_noise wraps both corners of the lattice, including in negative map coordinates.
            const float x0 = ix - floorf(ix / 289.0f) * 289.0f;
            const float y0 = iy - floorf(iy / 289.0f) * 289.0f;
            const float x1 = x0 == 288.0f ? 0.0f : x0 + 1.0f;
            const float y1 = y0 == 288.0f ? 0.0f : y0 + 1.0f;
            const float bottom = std::lerp(puddle_hash(x0, y0), puddle_hash(x1, y0), fx);
            const float top    = std::lerp(puddle_hash(x0, y1), puddle_hash(x1, y1), fx);
            return std::lerp(bottom, top, fy);
        }

        float puddle_basin(float x, float z)
        {
            return puddle_noise(x * 0.12f, z * 0.12f) * 0.5f +
                   puddle_noise(x * 0.4f + 13.7f, z * 0.4f + 5.3f) * 0.3f +
                   puddle_noise(x * 1.1f + 41.3f, z * 1.1f + 27.1f) * 0.2f;
        }

        void grid_tick(const Vector3& camera_position)
        {
            SP_PROFILE_CPU();

            if (!grid.initialized)
            {
                grid_reset();
            }

            grid.origin_x = static_cast<int32_t>(floorf(camera_position.x / cell_size)) - static_cast<int32_t>(resolution / 2);
            grid.origin_z = static_cast<int32_t>(floorf(camera_position.z / cell_size)) - static_cast<int32_t>(resolution / 2);

            // Every row uses the same X addresses and every column the same Z.
            // Once caught up, visit only incoming strips, still in slot order.
            const bool backlog = pending.size() > ray_budget;
            array<uint32_t, resolution> incoming_x;
            uint32_t incoming_count = 0;
            for (uint32_t sx = 0; sx < resolution; ++sx)
            {
                const int32_t cell_x = grid.origin_x + wrap(static_cast<int32_t>(sx) - grid.origin_x);
                if (grid.cell_x[sx] != cell_x) incoming_x[incoming_count++] = sx;
            }
            pending.clear();
            for (uint32_t sz = 0; sz < resolution; sz++)
            {
                const int32_t cell_z = grid.origin_z + wrap(static_cast<int32_t>(sz) - grid.origin_z);
                const bool full_row = backlog || grid.cell_z[sz * resolution] != cell_z;
                const uint32_t count = full_row ? resolution : incoming_count;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t sx    = full_row ? i : incoming_x[i];
                    const int32_t cell_x = grid.origin_x + wrap(static_cast<int32_t>(sx) - grid.origin_x);
                    const uint32_t slot  = sz * resolution + sx;
                    if (grid.cell_x[slot] != cell_x || grid.cell_z[slot] != cell_z)
                    {
                        grid.cell_x[slot]  = cell_x;
                        grid.cell_z[slot]  = cell_z;
                        grid.heights[slot] = height_exposed;
                        grid.traced[slot]  = 0;
                    }

                    if (!grid.traced[slot])
                    {
                        const float dx = (cell_x + 0.5f) * cell_size - camera_position.x;
                        const float dz = (cell_z + 0.5f) * cell_size - camera_position.z;
                        pending.emplace_back(dx * dx + dz * dz, slot);
                    }
                }
            }

            // new cells nearest the camera first, what is right in front of you matters most
            const float top_y = camera_position.y + ray_headroom;
            array<uint32_t, ray_budget> slots;
            array<Vector3, ray_budget> origins;
            array<float, ray_budget> heights;
            uint32_t rays = 0;
            auto queue_ray = [&](uint32_t slot)
            {
                slots[rays] = slot;
                origins[rays++] = Vector3((grid.cell_x[slot] + 0.5f) * cell_size, top_y, (grid.cell_z[slot] + 0.5f) * cell_size);
            };
            uint32_t budget   = ray_budget;
            if (!pending.empty())
            {
                const size_t count = min<size_t>(pending.size(), budget);
                if (count < pending.size())
                {
                    nth_element(pending.begin(), pending.begin() + count, pending.end());
                }
                for (size_t i = 0; i < count; i++)
                {
                    queue_ray(pending[i].second);
                }
                budget -= static_cast<uint32_t>(count);
            }

            // what is left refreshes the window round robin so streamed in or moved geometry is picked up.
            // On dry days the shelter grid only serves ambient falling leaves, so trim steady-state refreshes.
            const uint32_t refresh_cap = (rain > 0.0f || wetness > 0.0f) ? ray_refresh : max<uint32_t>(1u, ray_refresh / 4u);
            budget = min(budget, refresh_cap);
            for (uint32_t i = 0; i < budget; i++)
            {
                queue_ray(grid.refresh_cursor);
                grid.refresh_cursor = (grid.refresh_cursor + 1) % cell_count;
            }

            PhysicsWorld::RaycastStaticHeights(origins.data(), heights.data(), rays, ray_length, height_exposed);
            for (uint32_t i = 0; i < rays; ++i)
            {
                grid.heights[slots[i]] = heights[i];
                grid.traced[slots[i]]  = 1;
            }
        }

        ParticleSystem* rain_particles(bool create)
        {
            Entity* entity = rain_entity_id ? World::GetEntityById(rain_entity_id) : nullptr;
            if (!entity && create)
            {
                entity = World::CreateEntity();
                entity->SetObjectName("weather_rain");
                entity->SetTransient(true);
                rain_entity_id = entity->GetObjectId();

                ParticleSystem* particles = entity->AddComponent<ParticleSystem>();
                particles->ApplyPreset(ParticlePreset::Rain);
                particles->SetMaxParticles(drops_max);
                particles->SetLifetime(drops_lifetime);
                // the same rain the car body and the lens are hit by (water_drops.h): it falls at terminal speed and drifts with the full wind
                particles->SetStartSpeed(water_drops::rain_fall_speed);
                particles->SetGravityModifier(-1.0f);
                particles->SetDrag(9.81f / water_drops::rain_fall_speed); // terminal speed is g / drag
                particles->SetEmissionRadius(drops_radius);
                particles->SetEmissionDirection(Vector3::Down);
                particles->SetEmissionConeAngle(0.04f);
                particles->SetDirectionalBlend(1.0f);
                particles->SetStartSize(0.014f);
                particles->SetEndSize(0.014f);
                // water barely scatters, a streak is mostly the sky refracted through it, a faint grey and not white
                particles->SetStartColor(Color(0.46f, 0.49f, 0.53f, 0.13f));
                particles->SetEndColor(Color(0.46f, 0.49f, 0.53f, 0.11f));
                particles->SetVelocityStretch(5.0f);
                particles->SetWindInfluence(1.0f);
                particles->SetTurbulenceStrength(0.0f);
                particles->SetBlendMode(ParticleBlendMode::Alpha);
                particles->SetLightingMode(ParticleLightingMode::Lit);
                particles->SetRainOccluded(true);
            }

            return entity ? entity->GetComponent<ParticleSystem>() : nullptr;
        }

        AudioSource* rain_audio(bool create)
        {
            Entity* entity = sound_entity_id ? World::GetEntityById(sound_entity_id) : nullptr;
            if (!entity && create)
            {
                entity = World::CreateEntity();
                entity->SetObjectName("weather_rain_sound");
                entity->SetTransient(true);
                sound_entity_id = entity->GetObjectId();

                AudioSource* audio = entity->AddComponent<AudioSource>();
                audio->SetIs3d(false);
                audio->SetLoop(true);
                audio->SetPlayOnStart(false);
                audio->SetVolume(0.0f);
                audio->SetGroup(AudioGroup::Ambience);
            }

            return entity ? entity->GetComponent<AudioSource>() : nullptr;
        }

        void tick_particles(const Vector3& camera_position, float delta_time)
        {
            ParticleSystem* particles = rain_particles(rain > 0.0f);
            if (!particles)
                return;

            // rain called up in photo mode has to fall into the picture, the pause would hold it in the clouds
            static bool own_clock = false;
            const bool photo      = world_systems::GetConfig().photo.open && Engine::IsFlagSet(EngineMode::Paused);
            if (photo || own_clock)
            {
                particles->SetPlaybackMotion(photo ? delta_time : -1.0f, Vector3::Zero);
                own_clock = photo;
            }

            Entity* entity = particles->GetEntity();
            if (rain <= 0.0f)
            {
                // stop emitting and let the drops already in the air land
                particles->SetEmissionRate(0.0f);
                if (!particles->HasLiveParticles() && entity->GetActive())
                {
                    entity->SetActive(false);
                }
                return;
            }

            if (!entity->GetActive())
            {
                entity->SetActive(true);
            }

            // drizzle is sparse fine drops, a downpour is dense and fat
            particles->SetEmissionRate(drops_per_second * rain * (0.35f + 0.65f * rain));
            float size = 0.004f + 0.003f * rain;
            particles->SetStartSize(size);
            particles->SetEndSize(size);

            Vector3 lead = camera_velocity * drops_lead_seconds;
            lead.y       = 0.0f;
            entity->SetPosition(camera_position + lead + Vector3(0.0f, drops_height, 0.0f));
        }

        void tick_audio()
        {
            AudioSource* audio = rain_audio(rain > 0.0f || wetness > 0.0f);
            if (!audio)
                return;

            rain_sound::synthesizer& synth = rain_sound::get_synthesizer();
            call_once(sound_once, [&synth]()
            {
                synth.initialize(AudioSource::GetDeviceSampleRate());
            });

            if (!audio->IsSynthesisMode())
            {
                audio->SetSynthesisMode(true, [](float* buffer, int frames)
                {
                    rain_sound::get_synthesizer().generate(buffer, frames);
                });
            }

            synth.set_parameters(rain, shelter);

            if (rain > 0.0f)
            {
                // 2d and unattenuated, so it sits well under the car's 3d sources
                audio->SetVolume(0.05f);
                if (!audio->IsPlaying())
                {
                    audio->StartSynthesis();
                }
            }
            else if (audio->IsPlaying())
            {
                audio->StopSynthesis();
            }
        }
    }

    void Weather::Reset()
    {
        initialized = false;
        rain = wetness = puddles = shelter = 0.0f;
        rain_entity_id = sound_entity_id = 0;
        camera_has_last = false;
        camera_velocity = Vector3::Zero;
        grid.initialized = false;
        pending.clear();
    }

    void Weather::Tick(float delta_time)
    {
        SP_PROFILE_CPU();

        delta_time = clamp(delta_time, 0.0f, 0.1f);
        rain = Environment::GetRain();

        // a freshly loaded world starts in the state its weather would have settled into
        if (!initialized)
        {
            initialized = true;
            wetness         = rain > 0.0f ? 1.0f : 0.0f;
            puddles         = rain * 0.75f;
            camera_has_last = false;
            grid.initialized = false;
        }

        // soaking takes seconds in a downpour, drying takes minutes
        if (rain > 0.0f)
        {
            wetness = min(1.0f, wetness + delta_time * (0.02f + 0.13f * rain));
        }
        else
        {
            wetness = max(0.0f, wetness - delta_time / 100.0f);
        }

        // puddles fill over a minute of steady rain and drain slower than they fill
        const float puddles_target = rain * 0.75f;
        if (puddles < puddles_target)
        {
            puddles = min(puddles_target, puddles + delta_time * rain / 60.0f);
        }
        else
        {
            puddles = max(puddles_target, puddles - delta_time / 240.0f);
        }


        Camera* camera = World::GetCamera();
        if (!camera)
            return;

        const Vector3 camera_position = camera->GetEntity()->GetPosition();
        if (camera_has_last && delta_time > 0.0f)
        {
            Vector3 velocity = (camera_position - camera_last) / delta_time;
            // a teleport is not a velocity
            if (velocity.Length() > 150.0f)
            {
                velocity = Vector3::Zero;
            }
            camera_velocity = Vector3::Lerp(camera_velocity, velocity, min(1.0f, delta_time * 4.0f));
        }
        camera_last     = camera_position;
        camera_has_last = true;

        shelter_active    = rain > 0.0f || wetness > 0.0f || shelter_requested;
        shelter_requested = false;
        if (shelter_active)
        {
            grid_tick(camera_position);

            PhysicsRaycastHit hit;
            const float sheltered = PhysicsWorld::RaycastStatic(camera_position, Vector3::Up, 80.0f, hit) ? 1.0f : 0.0f;
            shelter += (sheltered - shelter) * min(1.0f, delta_time * 3.0f);
        }

        tick_particles(camera_position, delta_time);
        tick_audio();
    }

    float Weather::GetRain()
    {
        return rain;
    }

    void Weather::RequestShelter()
    {
        shelter_requested = true;
    }

    bool Weather::IsShelterActive()
    {
        return shelter_active;
    }

    float Weather::GetWetness()
    {
        return wetness;
    }

    float Weather::GetPuddliness()
    {
        return max(World::GetPuddliness(), puddles);
    }

    float Weather::GetRainPuddliness()
    {
        return puddles;
    }

    void Weather::SetWetness(float wetness_value, float puddles_value)
    {
        // a later first tick would overwrite the state with the settled one
        initialized = true;
        wetness     = clamp(wetness_value, 0.0f, 1.0f);
        puddles     = clamp(puddles_value, 0.0f, 1.0f);
    }

    float Weather::GetWaterDepth(const Vector3& position, bool porous)
    {
        const bool weathered = rain > 0.0f || wetness > 0.0f || puddles > 0.0f;
        const float exposure = weathered ? grid_exposure(position) : 0.0f;

        // the sheet a downpour keeps running across sealed ground, about a millimetre at full rain, soil drinks most of it
        const float film = wetness * exposure * (0.00008f + 0.0009f * rain) * (porous ? 0.3f : 1.0f);

        // Match ground_water_apply's drainage and basin. The renderer also resolves sub-tread material relief.
        const float puddliness = max(World::GetPuddliness(), puddles * exposure * (porous ? 0.55f : 0.7f));
        float standing = 0.0f;
        if (puddliness > 0.0f)
        {
            const float ragged = puddle_noise(position.x * 4.3f + 7.1f, position.z * 4.3f + 3.9f) * 0.05f;
            const float height = puddle_basin(position.x, position.z) + ragged + (porous ? 0.035f : 0.0f);
            const float level  = std::lerp(0.25f, 0.45f, puddliness);
            const float fade   = clamp(puddliness / 0.15f, 0.0f, 1.0f);
            standing           = max(0.0f, level - height) * 0.125f * fade * fade * (3.0f - 2.0f * fade);
        }

        return film + standing;
    }

    float Weather::GetExposure(const Vector3& position)
    {
        return grid_exposure(position);
    }

    const float* Weather::GetOcclusionHeights()
    {
        return grid.heights.data();
    }

    Vector2 Weather::GetOcclusionMin()
    {
        return Vector2(grid.origin_x * cell_size, grid.origin_z * cell_size);
    }
}
