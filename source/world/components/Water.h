/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========
#include "Component.h"
#include <memory>
#include <algorithm>
#include <cmath>
//===================

namespace spartan
{
    class Mesh;
    class Material;

    // fft ocean surface, simulates the spectrum on the gpu and renders a camera-centered clipmap
    class Water : public Component
    {
    public:
        Water(Entity* entity);
        ~Water();

        // component
        void Initialize() override;
        void Tick() override;
        void Remove() override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;

        // Everyday controls. Wind supplies the wave spectrum; size changes its height.
        float GetWaveSize() const { return m_amplitude * m_displacement_scale; }
        void SetWaveSize(float size)
        {
            m_amplitude = Sanitize(size, 0.0f, 3.0f, 1.0f);
            m_displacement_scale = 1.0f;
            m_normal_strength = 1.0f;
            m_choppiness = 1.2f;
            m_cascade_count = cascade_max;
            PushToRenderer(true);
        }

        // Offshore swell height in metres that breaks on the terrain shoreline, 0 turns the surf off.
        float GetSurfSize() const { return m_surf_size; }
        void SetSurfSize(float size) { m_surf_size = Sanitize(size, 0.0f, 3.0f, 0.9f); }

        float GetClarity() const { return 1.0f - m_turbidity / 4.0f; }
        void SetClarity(float clarity)
        {
            m_turbidity = (1.0f - Sanitize(clarity, 0.0f, 1.0f, 0.75f)) * 4.0f;
            m_caustics_intensity = 1.0f;
        }

        enum Biome : uint32_t { None, Coastal, OpenOcean };
        enum Species : uint32_t { Fish, Shark, Jellyfish, Whale, Crab, Loggerhead, SpeciesCount };
        static constexpr uint32_t all_species = (1u << SpeciesCount) - 1;
        // Keep the original five for worlds with no explicit mask. Additional fauna are opt-in.
        static constexpr uint32_t default_species = (1u << Loggerhead) - 1;

        uint32_t GetBiome() const { return m_biome; }
        void SetBiome(uint32_t biome) { m_biome = biome <= OpenOcean ? biome : None; }
        uint32_t GetSpeciesMask() const { return m_species_mask; }
        void SetSpeciesMask(uint32_t mask) { m_species_mask = mask & all_species; }
        float GetPopulation() const { return m_population; }
        void SetPopulation(float value) { m_population = Sanitize(value, 0.0f, 1.0f, 0.65f); }

        // simulation parameters
        uint32_t GetCascadeCount() const
        {
            return m_cascade_count;
        }

        void SetCascadeCount(uint32_t count)
        {
            m_cascade_count =
                count < 1 ?
                1 :
                (
                    count > cascade_max ?
                    cascade_max :
                    count
                );
            PushToRenderer(true);
        }

        const float* GetCascadeLengths() const
        {
            return m_cascade_length;
        }

        float GetAmplitude() const
        {
            return m_amplitude;
        }

        void SetAmplitude(float amplitude)
        {
            m_amplitude = Sanitize(amplitude, 0.0f, 10.0f, 1.0f);
            PushToRenderer(true);
        }

        float GetChoppiness() const
        {
            return m_choppiness;
        }

        void SetChoppiness(float choppiness)
        {
            m_choppiness = Sanitize(choppiness, 0.0f, 4.0f, 1.2f);
            PushToRenderer(true);
        }

        float GetDisplacementScale() const
        {
            return m_displacement_scale;
        }

        void SetDisplacementScale(float scale)
        {
            m_displacement_scale = Sanitize(scale, 0.0f, 4.0f, 1.0f);
            PushToRenderer(true);
        }

        float GetNormalStrength() const
        {
            return m_normal_strength;
        }

        void SetNormalStrength(float strength)
        {
            m_normal_strength = Sanitize(strength, 0.0f, 4.0f, 1.0f);
            PushToRenderer(false);
        }

        float GetSeaLevel() const
        {
            return m_sea_level;
        }

        void SetSeaLevel(float level)
        {
            m_sea_level = Sanitize(level, -1000.0f, 1000.0f, 0.0f);
            PushToRenderer(false);
        }

        float GetTurbidity() const
        {
            return m_turbidity;
        }

        void SetTurbidity(float turbidity)
        {
            m_turbidity = Sanitize(turbidity, 0.0f, 4.0f, 1.0f);
        }

        float GetCausticsIntensity() const
        {
            return m_caustics_intensity;
        }

        void SetCausticsIntensity(float intensity)
        {
            m_caustics_intensity = Sanitize(intensity, 0.0f, 4.0f, 1.0f);
        }

    private:
        static constexpr uint32_t cascade_max = 4;

        static float Sanitize(float value, float low, float high, float fallback)
        {
            return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
        }

        void BuildSurface();
        void PushToRenderer(bool spectrum_dirty);

        // four cascades from swells to microwaves, the spectrum is normalized so wind speed alone dictates the sea state
        uint32_t m_cascade_count              = cascade_max;
        // the short bands divide the 250 m tile that carries the whitecaps, so the strain they add to it tiles with it
        float m_cascade_length[cascade_max]   = { 1000.0f, 250.0f, 62.5f, 15.625f };
        float m_amplitude           = 1.0f;
        float m_choppiness          = 1.2f; // automatic crest sharpening
        float m_displacement_scale  = 1.0f;
        float m_normal_strength     = 1.0f;
        float m_sea_level           = 0.0f;
        float m_surf_size           = 0.9f;

        uint32_t m_biome        = None;
        uint32_t m_species_mask = default_species;
        float m_population      = 0.65f;

        // water body optics, read by the renderer each frame, they do not touch the spectrum
        float m_turbidity           = 1.0f; // suspended particles, affects transmission and underwater lighting
        float m_caustics_intensity  = 1.0f; // brightness of the sun caustics on submerged geometry

        // clipmap geometry
        uint32_t m_clipmap_resolution = 128; // outer rings, the two innermost use twice this resolution
        uint32_t m_clipmap_levels     = 10;
        float m_clipmap_base_cell     = 0.125f;
        float m_horizon_extent        = 150000.0f; // flat skirt half-extent in meters

        // owned resources, kept alive beyond any single frame
        std::shared_ptr<Mesh> m_mesh         = nullptr;
        std::shared_ptr<Material> m_material = nullptr;
    };
}
