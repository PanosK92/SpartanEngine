/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include <memory>
#include <array>
#include <vector>
#include "../../resource/i_resource.h"
#include "color.h"
//================================

namespace spartan
{
    class RHI_Texture;

    enum class MaterialTextureType
    {
        Color,
        Roughness, // packed g
        Metalness, // packed b
        Normal,
        Occlusion, // packed r
        Emission,
        Height,    // packed a
        AlphaMask, // packed into color a
        Packed,    // occlusion, roughness, metalness, height
        Max
    };

    enum class MaterialProperty
    {
        // system / meta
        Gltf,                       // imported from gltf file
    
        // world / geometry context
        WorldHeight,                // height of the mesh
        WorldWidth,                 // width of the mesh
        WorldSpaceUv,               // use world-space uvs
        Tessellation,               // enable tessellation
    
        // core pbr
        ColorR,                     // base color red
        ColorG,                     // base color green
        ColorB,                     // base color blue
        ColorA,                     // base color alpha
        Roughness,                  // surface roughness
        Metalness,                  // metallic factor
        Normal,                     // normal map
        Height,                     // height map
    
        // extended pbr
        Clearcoat,                  // extra reflective layer
        Clearcoat_Roughness,        // roughness of clearcoat
        Anisotropic,                // anisotropy level
        AnisotropicRotation,        // anisotropy direction
        Sheen,                      // velvet-like reflection at grazing angles
        SheenColorR,                // sheen color red, black derives the sheen from the base color (gltf sheenColorFactor)
        SheenColorG,                // sheen color green
        SheenColorB,                // sheen color blue
        SheenRoughness,             // sheen roughness, used with a sheen color (gltf sheenRoughnessFactor)
        SubsurfaceScattering,       // light scattering through surface
        SubsurfaceRadius,           // how far light travels under the surface in meters, 0 keeps the cheap wrapped diffuse
        SubsurfaceColorR,           // red travel distance as a fraction of the radius, skin is around 1.0, 0.35, 0.18
        SubsurfaceColorG,           // green travel distance as a fraction of the radius
        SubsurfaceColorB,           // blue travel distance as a fraction of the radius
        FlakeStrength,              // automotive metallic flake intensity
        FlakeScale,                 // automotive metallic flake density
        PearlStrength,              // view dependent pearl color shift
        PearlColorR,                // pearl color red
        PearlColorG,                // pearl color green
        PearlColorB,                // pearl color blue
        CoatTintR,                  // tinted clearcoat red
        CoatTintG,                  // tinted clearcoat green
        CoatTintB,                  // tinted clearcoat blue
        CoatTintStrength,           // tinted clearcoat strength
        Iridescence,                // thin film interference over the specular and the flakes (gltf KHR_materials_iridescence factor)
        IridescenceThickness,       // thin film thickness in nanometres, sets which hues the film shifts through
        Ior,                        // index of refraction
        Absorption,                 // beer lambert dye density for glass, independent of alpha
        Thickness,                  // glass shell thickness in meters
        PaintPreset,                // selected paint preset
        SurfacePreset,              // selected surface preset
        NormalFromAlbedo,           // derive normal from albedo
        EmissiveFromAlbedo,         // derive emissive from albedo, value is 0-1 intensity
        EmissiveColorR,             // emissive color red, tints the emission map, or emits on its own without one (gltf emissiveFactor)
        EmissiveColorG,             // emissive color green
        EmissiveColorB,             // emissive color blue
        EmissiveIntensity,          // emission multiplier (gltf KHR_materials_emissive_strength)
        AlphaCutoff,                // texture alpha at or below this is cut out, 0 ignores texture alpha (gltf alphaCutoff, OPAQUE)
        AlphaBlend,                 // below full opacity the surface blends over the background instead of acting as glass (gltf BLEND)
    
        // texture transforms
        TextureTilingX,             // tiling along x axis
        TextureTilingY,             // tiling along y axis
        TextureOffsetX,             // offset along x axis
        TextureOffsetY,             // offset along y axis
        TextureInvertX,             // invert texture along x axis (mirror horizontally)
        TextureInvertY,             // invert texture along y axis (mirror vertically)
        TextureRotation,            // rotate texture in 90 degree increments (0, 90, 180, 270)
    
        // special effects
        IsTerrain,                  // slope-based texture mapping
        IsGrassBlade,               // grass blade specific effects
        IsFlower,                   // flower specific effects
        WindAnimation,              // 0 still, 1 woody sway, 2 flexible stems
        ColorVariationFromInstance, // per-instance color variation
        IsWater,                    // water flow animation
        MotionBlurRadial,           // rotational motion blur instead of linear (wheels)
        IsSkidMark,                 // ribbon fade stored in the tangent, full width alpha in and out
        TerrainBlend,               // how far the terrain creeps over this surface, 0 opts out
        TerrainBlendSharpness,      // 0 is a long gradient, 1 is a hard waterline
        TerrainCoating,             // terrain cover on upward-facing ledges, 0 opts out
        TerrainCoatingScale,        // metres per coating patch
    
        // render settings
        CullMode,                   // face culling mode

        IsFoliage,                  // thin leaves/petals, allows light through the back side
        IsHair,                     // hair, eyebrows, eyelashes and beard: stochastic temporal alpha coverage and Marschner dual-lobe shading
        IsRoadSurface,              // subtle world-space asphalt weathering
        IsRoadPaint,                // worn mineral road paint
        RoadHalfWidth,              // half the asphalt width in metres, lets the road shader find the edges
    
        ThinWalled,                  // transmission through a pane that does not enclose a medium

        IsGuardrail,                // galvanized roadside hardware

        IsRiver,                    // flowing water with downstream mesh coordinates
        IsRoadShoulder,             // gravel U is signed distance from the pavement in texture repeats
        Retroreflection,            // light sent back to its source by prismatic sheeting, cd/lx/m2 for white at 0.2 degrees, metal texels opt out
        Max                         // total number of properties
    };

    enum class MaterialIor
    {
        Air,
        Water,
        Eyes,
        Glass,
        Sapphire,
        Diamond,
        Max
    };

    enum class MaterialPaintPreset
    {
        GlossSolid,
        Metallic,
        Satin,
        Matte,
        Pearl,
        Candy,
        Chameleon,
        Max
    };

    enum class MaterialSurfacePreset
    {
        GlassClear,
        GlassTinted,
        HeadlightLens,
        TaillightLens,
        RubberTire,
        CarbonFiber,
        Chrome,
        PolishedMetal,
        BrakeDisc,
        Leather,
        BlackPlastic,
        EmissiveRedLight,
        EmissiveWhiteLight,
        Max
    };

    class Material : public IResource
    {
    public:
        // Batch property/texture edits into one final asset write.
        class ScopedEdit
        {
        public:
            explicit ScopedEdit(Material& material);
            ~ScopedEdit();
            ScopedEdit(const ScopedEdit&) = delete;
            ScopedEdit& operator=(const ScopedEdit&) = delete;
        private:
            Material& m_material;
        };

        Material();
        ~Material() = default;

        static const uint32_t slots_per_texture = 4;
        using TextureBindings = std::array<std::shared_ptr<RHI_Texture>, static_cast<uint32_t>(MaterialTextureType::Max) * slots_per_texture>;

        // iresource
        bool LoadFromFile(const std::string& file_path) override;
        void SaveToFile(const std::string& file_path) override;
        std::function<void()> CreateSaveTask(const std::string& file_path) override;

        // textures
        void SetTexture(const MaterialTextureType texture_type, RHI_Texture* texture, const uint8_t slot = 0, const bool auto_adjust_multiplier = true);
        void SetTexture(const MaterialTextureType texture_type, std::shared_ptr<RHI_Texture> texture, const uint8_t slot = 0);
        void SetTexture(const MaterialTextureType texture_type, const std::string& file_path, const uint8_t slot = 0);
        // Set O/R/M/H source paths together, reusing a cached compressed packed texture when source files are unchanged.
        void SetPackedSources(const uint8_t slot, const std::string& occlusion_path, const std::string& roughness_path, const std::string& metalness_path, const std::string& height_path);
        bool HasTextureOfType(const std::string& path) const;
        bool HasTextureOfType(const MaterialTextureType texture_type) const;
        std::string GetTexturePathByType(const MaterialTextureType texture_type, const uint8_t slot = 0);
        std::vector<std::string> GetTexturePaths();
        RHI_Texture* GetTexture(const MaterialTextureType texture_type, const uint8_t slot = 0);
        TextureBindings GetTextureBindings() const;
        const std::array<RHI_Texture*, static_cast<uint32_t>(MaterialTextureType::Max) * slots_per_texture>& GetTextures() const { return m_textures; }
        bool IsPackedFromDisk(const uint8_t slot) const { return m_packed_from_disk[slot]; }

        // index of refraction
        static float EnumToIor(const MaterialIor ior);
        static MaterialIor IorToEnum(const float ior);

        // properties
        float GetProperty(const MaterialProperty property_type) const { return m_properties[static_cast<uint32_t>(property_type)]; }
        void SetProperty(const MaterialProperty property_type, const float value);
        // for values derived at runtime on every load, the asset on disk is left as authored
        void SetPropertyRuntime(const MaterialProperty property_type, const float value) { SetPropertyInternal(property_type, value, false); }
        void SetColor(const Color& color);
        bool IsTransparent() const { return GetProperty(MaterialProperty::ColorA) < 1.0f; }
        bool UsesAlphaMask();
        bool IsAlphaTested();
        // false on a device without hull and domain stages, the surface then draws through the regular path
        bool IsTessellated() const;

        // presets
        void ApplyPaintPreset(MaterialPaintPreset preset, const Color& color, bool save = true);
        void ApplySurfacePreset(MaterialSurfacePreset preset, bool save = true);
        std::shared_ptr<Material> Clone(const std::string& resource_name) const;

        // misc
        void PrepareForGpu();
        uint32_t GetUsedSlotCount() const;
        void SetIndex(const uint32_t index) { m_index = index; }
        uint32_t GetIndex() const           { return m_index; }
        // renderer scans over every render mark each shared material once instead of hashing ids,
        // every scan takes a fresh stamp so scans on the render thread never see each other's marks
        static uint64_t NewVisitStamp()              { return ++m_visit_stamp_counter; }
        bool Visit(const uint64_t stamp)             { if (m_visit_stamp == stamp) return false; m_visit_stamp = stamp; return true; }
        uint32_t GetRevision() const        { return m_revision; }
        static uint32_t GetGlobalRevision() { return m_global_revision; }
        const std::array<float, static_cast<uint32_t>(MaterialProperty::Max)>& GetProperties() const { return m_properties; }
        void ClearPackedTextures();

    private:
        uint32_t m_save_defer_count = 0;
        bool m_save_deferred = false;

        void SetPropertyInternal(MaterialProperty property_type, float value, bool save);
        void SetColorInternal(const Color& color, bool save);
        void SaveEdit();
        void ResetPresetProperties(bool save);
        bool IsPackableTextureType(MaterialTextureType type) const;
        void bump_revision()
        {
            m_revision++;
            m_global_revision++;
        }

        std::array<RHI_Texture*, static_cast<uint32_t>(MaterialTextureType::Max) * slots_per_texture> m_textures;
        std::array<float, static_cast<uint32_t>(MaterialProperty::Max)> m_properties;
        uint32_t m_index        = 0;
        uint64_t m_visit_stamp  = 0;
        inline static uint64_t m_visit_stamp_counter = 0;
        uint32_t m_revision     = 1; // bumps on texture/property edits so the renderer can skip full hashing
        inline static uint32_t m_global_revision = 1;
        bool m_setting_packed_sources = false;
        bool m_needs_repack     = true; // starts true so first PrepareForGpu() packs textures
        // per slot, the packed texture was loaded from disk and none of its sources changed since
        std::array<bool, slots_per_texture> m_packed_from_disk = {};
        std::array<uint64_t, slots_per_texture> m_packed_cache_keys = {};
        // A material can outlive the component or cache entry that supplied its textures.
        TextureBindings m_texture_owners;
        // recursive, PrepareForGpu holds this while pack_textures calls SetTexture
        // GetTexture stays unlocked, draw/sort call it every frame
        mutable std::recursive_mutex m_mutex;
    };
}
