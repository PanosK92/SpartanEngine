/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========================
#include "component.h"
#include "../../rendering/materials/color.h"
#include "../../math/vector3.h"
//===================================

namespace spartan
{
    class RHI_Texture;

    enum class ParticlePreset : uint32_t
    {
        Custom,     // user-defined values
        Fire,       // campfire-style flames
        Smoke,      // rising dark smoke
        Steam,      // soft white vapor
        Sparks,     // bright metallic sparks
        Dust,       // kicked-up ground dust
        Snow,       // falling snowflakes
        Rain,       // downpour streaks
        Confetti,   // celebratory burst
        Fireflies,  // slow-drifting glowing dots
        Blood,      // impact splatter
        Magic,      // arcane energy swirl
        Explosion,  // short-lived blast
        Waterfall,  // cascading water mist
        Embers,     // floating hot embers rising from fire
        TireSmoke,  // white burnout/drift smoke from wheels
        Exhaust,    // thin exhaust fumes from tailpipe
        Count
    };

    enum class ParticleBlendMode : uint32_t
    {
        Alpha,
        Premultiplied,
        Additive,
        Count
    };

    enum class ParticleLightingMode : uint32_t
    {
        Lit,
        Unlit,
        Emissive,
        Count
    };

    enum class ParticleRenderMode : uint32_t
    {
        Billboard,
        Volumetric,
        Leaf,       // procedural fluttering leaf silhouette
        Seed,       // fine airborne seed filaments
        Firefly,    // small pulsing luminous core
        LeafLitter, // surface-seeded leaves, lifted by wind into the leaf simulation
        Vapor,      // soft, evolving wisps for thin exhaust
        GrassClipping, // short, tumbling blades with finite ballistic lifetimes
        WaterJet,   // droplets break into spray on returning to the emitter's water level
        WaterSpray, // sheets of water that tear into threads and drops, for tyres in standing water
        DirtSpray,  // the same thrown sheet made of soil grains and fines
        Clod,       // tumbling crumbs of soil and small stones
        Count
    };

    class ParticleSystem : public Component
    {
    public:
        ParticleSystem(Entity* entity);
        ~ParticleSystem() = default;

        //= COMPONENT ================================
        void Tick() override;
        void CopyFrom(const Component& source) override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;
        //============================================

        // preset
        ParticlePreset GetPreset() const              { return m_preset; }
        void ApplyPreset(ParticlePreset preset);

        // max particles
        uint32_t GetMaxParticles() const       { return m_max_particles; }
        void SetMaxParticles(uint32_t count)   { m_max_particles = count; m_preset = ParticlePreset::Custom; }

        // emission rate (particles per second)
        float GetEmissionRate() const          { return m_emission_rate; }
        void SetEmissionRate(float rate)       { m_emission_rate = rate; m_preset = ParticlePreset::Custom; }

        // lifetime in seconds
        float GetLifetime() const              { return m_lifetime; }
        void SetLifetime(float lifetime)       { m_lifetime = lifetime; m_preset = ParticlePreset::Custom; }

        // initial speed
        float GetStartSpeed() const            { return m_start_speed; }
        void SetStartSpeed(float speed)        { m_start_speed = speed; m_preset = ParticlePreset::Custom; }

        // size over lifetime
        float GetStartSize() const             { return m_start_size; }
        void SetStartSize(float size)          { m_start_size = size; m_preset = ParticlePreset::Custom; }
        float GetEndSize() const               { return m_end_size; }
        void SetEndSize(float size)            { m_end_size = size; m_preset = ParticlePreset::Custom; }

        // color over lifetime
        const Color& GetStartColor() const     { return m_start_color; }
        void SetStartColor(const Color& color) { m_start_color = color; m_preset = ParticlePreset::Custom; }
        const Color& GetEndColor() const       { return m_end_color; }
        void SetEndColor(const Color& color)   { m_end_color = color; m_preset = ParticlePreset::Custom; }

        // gravity
        float GetGravityModifier() const       { return m_gravity_modifier; }
        void SetGravityModifier(float gravity) { m_gravity_modifier = gravity; m_preset = ParticlePreset::Custom; }

        // emission shape (sphere radius)
        float GetEmissionRadius() const        { return m_emission_radius; }
        void SetEmissionRadius(float radius)   { m_emission_radius = radius; m_preset = ParticlePreset::Custom; }

        // emission direction
        const math::Vector3& GetEmissionDirection() const { return m_emission_direction; }
        void SetEmissionDirection(const math::Vector3& direction);
        float GetEmissionConeAngle() const                { return m_emission_cone_angle; }
        void SetEmissionConeAngle(float angle);
        float GetDirectionalBlend() const                 { return m_directional_blend; }
        void SetDirectionalBlend(float blend);

        // particle texture, sampled as a billboard mask when set, otherwise a procedural circle is used
        RHI_Texture* GetTexture() const        { return m_texture; }
        void SetTexture(RHI_Texture* texture)  { m_texture = texture; }
        void SetTexture(const std::string& file_path);

        // rendering
        ParticleBlendMode GetBlendMode() const;
        void SetBlendMode(ParticleBlendMode mode);
        ParticleLightingMode GetLightingMode() const;
        void SetLightingMode(ParticleLightingMode mode);
        ParticleRenderMode GetRenderMode() const;
        void SetRenderMode(ParticleRenderMode mode);
        float GetEmissiveStrength() const;
        void SetEmissiveStrength(float strength);
        float GetSoftDepthScale() const;
        void SetSoftDepthScale(float scale);
        float GetVolumeDensity() const;
        void SetVolumeDensity(float density);
        float GetVolumeAnisotropy() const;
        void SetVolumeAnisotropy(float anisotropy);
        float GetVolumeShadowing() const;
        void SetVolumeShadowing(float shadowing);

        // Runtime contact plane for ballistic debris. Zero disables this cheaper collision path.
        const math::Vector4& GetGroundPlane() const { return m_ground_plane; }
        void SetGroundPlane(const math::Vector4& plane) { m_ground_plane = plane; }

        // weather rain, particles are born in a slab instead of a sphere and die on the first surface the rain occlusion grid says is above them
        bool GetRainOccluded() const          { return m_rain_occluded; }
        void SetRainOccluded(bool occluded)   { m_rain_occluded = occluded; }

        // Runtime source for newly shed leaves. Authored emitters use their own color ramp.
        void SetLeafSource(uint32_t material, uint32_t instance) { m_leaf_material = material; m_leaf_instance = instance; }
        uint32_t GetLeafMaterial() const { return m_leaf_material; }
        uint32_t GetLeafInstance() const { return m_leaf_instance; }

        // Permit surface seeding in view, where new leaves fade in.
        bool GetSeedVisible() const           { return m_seed_visible; }
        void SetSeedVisible(bool visible)     { m_seed_visible = visible; }

        // simulation
        float GetDrag() const;
        void SetDrag(float drag);
        float GetTurbulenceStrength() const;
        void SetTurbulenceStrength(float strength);
        float GetWindInfluence() const;
        void SetWindInfluence(float influence);
        float GetVelocityInheritance() const;
        void SetVelocityInheritance(float inheritance);
        float GetVelocityStretch() const;
        float GetJetWaterline() const; // where a water jet lands, the water under it or its own height without any
        void SetVelocityStretch(float stretch);

        // wheel vortex, particles orbit an axle so smoke leaves the contact patch backwards and curls up
        // behind the tire, centre and axis are world space and expected to be driven per frame
        const math::Vector3& GetVortexCenter() const;
        void SetVortexCenter(const math::Vector3& center);
        const math::Vector3& GetVortexAxis() const;
        void SetVortexAxis(const math::Vector3& axis);
        float GetVortexStrength() const;
        void SetVortexStrength(float strength);
        float GetVortexRadius() const;
        void SetVortexRadius(float radius);

        // smoke that gasses off hot rises on its own, the lift fades as the plume entrains cold air
        float GetThermalStrength() const;
        void SetThermalStrength(float strength);
        float GetThermalDecay() const;
        void SetThermalDecay(float decay);
        // a jet running along the ground rolls up where it shears against the still air above it
        float GetRollupStrength() const;
        void SetRollupStrength(float strength);
        // counter rotating pair shed off the tread shoulders, only active while the emitter moves
        float GetWakeStrength() const;
        void SetWakeStrength(float strength);
        // warps the texture lookup over time so a puff boils instead of only rotating and scaling
        float GetChurnStrength() const;
        void SetChurnStrength(float strength);
        // distance from the emitter before world collision engages, an emitter buried inside geometry
        // such as an exhaust tip needs enough of this to clear the bodywork around it
        float GetCollisionClearance() const;
        void SetCollisionClearance(float distance);

        // bursts and flipbooks
        float GetSpawnBurst() const;
        void SetSpawnBurst(float count);
        void TriggerBurst(float count);
        uint32_t GetFlipbookRows() const;
        void SetFlipbookRows(uint32_t rows);
        uint32_t GetFlipbookColumns() const;
        void SetFlipbookColumns(uint32_t columns);
        float GetFlipbookFps() const;
        void SetFlipbookFps(float fps);

        // reusable effect assets
        const std::string& GetEffectPath() const;
        void SetEffectPath(const std::string& file_path);
        bool LoadEffect(const std::string& file_path);
        bool SaveEffect(const std::string& file_path);

        // runtime state consumed by the renderer
        // Transient replay emitters run on the take's clock while physics is paused.
        void SetPlaybackMotion(float delta_time, const math::Vector3& velocity)
        {
            m_playback_delta_time = delta_time;
            m_emitter_velocity = velocity;
        }
        // A newly created emitter might join the renderer one frame after a
        // seek. Keep its first short sweep pending until particles are consumed.
        void SeedPlayback() { m_playback_seed = true; }
        float GetSimulationStep(float world_step) const
        {
            if (m_playback_delta_time < 0.0f) return world_step;
            return m_playback_seed && m_playback_delta_time < 1.0f / 24.0f ? 1.0f / 24.0f : m_playback_delta_time;
        }
        bool IsReplaySource() const { return m_replay_hidden || m_playback_delta_time >= 0.0f; }
        void SetReplayHidden(bool hidden) { m_replay_hidden = hidden; }
        uint32_t ConsumeEmissionCount(float delta_time);
        void UpdateRuntime(const math::Vector3& position, float delta_time);
        const math::Vector3& GetEmitterVelocity() const;

        // true while particles emitted recently enough to still be alive, the renderer uses this to
        // keep the volumetric path off for emitters that hold buffer space but spawn nothing
        bool HasLiveParticles() const;

        // rate times lifetime is what the buffer settles at, the renderer budgets volumetric work
        // against this because the real count only exists on the gpu
        uint32_t GetEstimatedLiveParticles() const;

    private:
        void SaveProperties(pugi::xml_node& node) const;
        void LoadProperties(pugi::xml_node& node);
        void MarkCustom();

        ParticlePreset m_preset    = ParticlePreset::Fire;
        uint32_t m_max_particles   = 10000;
        float m_emission_rate      = 500.0f;
        float m_lifetime           = 3.0f;
        float m_start_speed        = 2.0f;
        float m_start_size         = 0.3f;
        float m_end_size           = 0.0f;
        Color m_start_color        = Color(1.0f, 0.8f, 0.4f, 1.0f);
        Color m_end_color          = Color(1.0f, 0.2f, 0.0f, 0.0f);
        float m_gravity_modifier   = -1.0f;
        float m_emission_radius    = 0.5f;
        math::Vector3 m_emission_direction = math::Vector3::Up;
        float m_emission_cone_angle        = 1.57f;
        float m_directional_blend          = 0.0f;
        ParticleBlendMode m_blend_mode     = ParticleBlendMode::Additive;
        ParticleLightingMode m_lighting_mode = ParticleLightingMode::Lit;
        ParticleRenderMode m_render_mode   = ParticleRenderMode::Billboard;
        float m_emissive_strength          = 0.0f;
        float m_soft_depth_scale            = 20.0f;
        float m_volume_density              = 1.0f;
        float m_volume_anisotropy           = 0.35f;
        float m_volume_shadowing            = 0.5f;
        math::Vector4 m_ground_plane = math::Vector4::Zero;
        bool m_rain_occluded         = false;
        uint32_t m_leaf_material = 0xffffffffu;
        uint32_t m_leaf_instance = 0;
        bool m_seed_visible          = false;
        float m_drag                        = 1.2f;
        float m_turbulence_strength         = 0.3f;
        float m_wind_influence              = 0.0f;
        float m_velocity_inheritance        = 0.0f;
        float m_velocity_stretch            = 0.0f;
        math::Vector3 m_vortex_center       = math::Vector3::Zero;
        math::Vector3 m_vortex_axis         = math::Vector3::Zero;
        float m_vortex_strength             = 0.0f;
        float m_vortex_radius               = 0.0f;
        float m_thermal_strength            = 0.0f;
        float m_thermal_decay               = 2.5f;
        float m_rollup_strength             = 0.0f;
        float m_wake_strength               = 0.0f;
        float m_churn_strength              = 0.0f;
        float m_collision_clearance         = 0.0f;
        float m_spawn_burst                 = 0.0f;
        uint32_t m_flipbook_rows            = 1;
        uint32_t m_flipbook_columns         = 1;
        float m_flipbook_fps                = 0.0f;
        std::string m_effect_path;
        RHI_Texture* m_texture              = nullptr; // owned by the resource cache
        float m_emission_remainder          = 0.0f;
        float m_pending_burst               = 0.0f;
        math::Vector3 m_last_position       = math::Vector3::Zero;
        math::Vector3 m_emitter_velocity    = math::Vector3::Zero;
        float m_playback_delta_time         = -1.0f;
        bool m_replay_hidden                = false;
        bool m_playback_seed                = false;
        bool m_has_last_position            = false;

        // Starts empty; emission extends this without shortening older particles' lifetimes.
        float m_live_time_remaining         = 0.0f;
    };
}
