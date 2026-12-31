/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include <array>
#include "component.h"
#include "render.h"
#include "../../math/matrix.h"
#include "../../math/frustum.h"
#include "../../math/rectangle.h"
#include "../../rendering/materials/color.h"
//================================

namespace spartan
{
    class Camera;
    class RHI_Texture;

    enum class LightType
    {
        Directional,
        Point,
        Spot,
        Area,
        Max
    };

    enum class LightIntensity
    {
        bulb_stadium,    // intense light used in stadiums for sports events, comparable to sunlight
        bulb_500_watt,   // a very bright domestic bulb or small industrial light
        bulb_150_watt,   // a bright domestic bulb, equivalent to an old-school incandescent bulb
        bulb_100_watt,   // a typical bright domestic bulb
        bulb_60_watt,    // a medium intensity domestic bulb
        bulb_25_watt,    // a low intensity domestic bulb, used for mood lighting or as a night light
        bulb_flashlight, // light emitted by an average flashlight, portable and less intense
        black_hole,      // no light emitted
        custom           // custom intensity
    };

    enum class LightIntensityUnit
    {
        Lux,
        Lumens
    };

    enum class LightPreset
    {
        dawn,        // sunrise - early morning with warm orange glow
        day,         // bright midday sun - direct sunlight at peak intensity
        dusk,        // sunset - evening with warm golden tones
        night,       // nighttime with soft moonlight
        david_lynch, // dreamy late afternoon - low sun, soft eerie light
        custom       // custom settings
    };

    enum LightFlags : uint32_t
    {
        Shadows            = 1U << 0,
        ShadowsScreenSpace = 1U << 1,
        Volumetric         = 1U << 2, // legacy serialization/API bit; atmospheric scattering is automatic
        DayNightCycle      = 1U << 3, // rotates the light according to the time of day (game time)
        RealTimeCycle      = 1U << 4, // derives the time of day from the real world time
        NoFlare            = 1U << 5  // something else draws its glow in the distance
    };

    struct LightSettings
    {
        uint32_t flags = 0;
        LightType type = LightType::Point;
        Color color = Color::standard_white;
        float temperature = 0.0f;
        LightIntensity intensity = LightIntensity::custom;
        float intensity_photometric = 2600.0f;
        LightPreset preset = LightPreset::custom;
        float range = 32.0f;
        float angle = math::deg_to_rad * 30.0f;
        float area_width = 1.0f;
        float area_height = 1.0f;
        float draw_distance = 512.0f;
        float shadow_distance = 64.0f;
        float volumetric_distance = 32.0f;
        std::string ies_profile;
    };

    class Light : public Component
    {
    public:
        Light(Entity* entity);
        ~Light();

        //= COMPONENT ================================
        void CopyFrom(const Component& source) override;
        LightSettings GetSettings() const;
        void ApplySettings(const LightSettings& settings);
        void Tick() override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;
        //============================================

        // flags
        uint32_t GetFlags() const                    { return m_flags; }
        bool GetFlag(const LightFlags flag)          { return flag == LightFlags::Volumetric || (m_flags & flag); }
        void SetFlags(uint32_t flags);
        void SetFlag(const LightFlags flag, const bool enable = true);

        // type
        const LightType GetLightType() const { return m_light_type; }
        void SetLightType(LightType type);

        // color
        void SetTemperature(const float temperature_kelvin);
        float GetTemperature() const { return m_temperature_kelvin; }
        void SetColor(const Color& rgb);
        const Color& GetColor() const { return m_color_rgb; }
        // shading color: atmospheric sun transmittance, or unit-luminance local-light chromaticity
        Color GetColorEffective() const;

        // intensity
        void SetIntensity(const float photometric_intensity);
        void SetIntensity(const LightIntensity intensity);
        float GetIntensityPhotometric() const { return m_intensity_photometric; }
        float GetIntensityLumens() const      { return m_intensity_photometric; } // legacy alias
        LightIntensity GetIntensity() const   { return m_intensity; }
        LightIntensityUnit GetIntensityUnit() const;
        // GPU scale: lux/683 for directional, candela/683 for point/spot,
        // nits/683 for area. These are different quantities, not electrical watts.
        float GetIntensityRadiometric() const;
        float GetIntensityWatt() const { return GetIntensityRadiometric(); } // legacy alias, not watts

        // preset
        void SetPreset(const LightPreset preset);
        LightPreset GetPreset() const { return m_preset; }

        // time of day, 0.0 = midnight, 0.5 = noon, 1.0 = next midnight, positions the sun for directional lights
        void SetTimeOfDay(const float time_of_day, const float yaw_degrees = 0.0f);

        // Legacy scripting/editor aliases for world environment settings.
        void SetCloudCoverage(const float coverage);
        float GetCloudCoverage() const;

        // rain, 0 = dry, 1 = downpour; stored by Environment, independent of light lifetime.
        void SetRain(const float rain);
        float GetRain() const;

        // range
        void SetRange(float range);
        auto GetRange() const { return m_range; }
        // Estimated distance to 0.25 lux in the brightest direction before the range fade.
        float GetRangeSensible() const;
        // on-axis illuminance in lux before the user-defined range fade
        float GetIlluminanceAt(const float distance) const;

        // angle
        void SetAngle(float angle_rad);
        auto GetAngle() const { return m_angle_rad; }

        // measured distribution (ies lm-63) for spot lights, it replaces the soft cone and sets the angle to the profile's extent
        // intensity stays the emitted flux in lumens, GetIesLumens is the flux the file itself specifies
        void SetIesProfile(const std::string& file_path);
        const std::string& GetIesProfile() const { return m_ies_file_path; }
        uint32_t GetIesSlot() const              { return m_light_type == LightType::Spot ? m_ies_slot : 0; }
        float GetIesLumens() const;
        float GetIesPeakCandela() const;

        // area light dimensions
        void SetAreaWidth(float width);
        float GetAreaWidth() const { return m_area_width; }
        void SetAreaHeight(float height);
        float GetAreaHeight() const { return m_area_height; }
        // sizes the area emitter rectangle to match the entity's own mesh extents along its right and up axes
        bool FitToMesh();

        // matrices
        const math::Matrix GetViewProjectionMatrix(uint32_t index) const { return m_matrix_view[index] * m_matrix_projection[index]; }

        // frustum
        bool IsInViewFrustum(Render* render, const uint32_t array_index) const;
        bool IsBoundsInViewFrustum(const math::BoundingBox& bounding_box, uint32_t array_index) const;

        // index
        void SetIndex(const uint32_t index) { m_index = index; }
        uint32_t GetIndex() const           { return m_index; }

        // screen space shadows slice index
        void SetScreenSpaceShadowsSliceIndex(const uint32_t index) { m_screen_space_shadows_slice_index = index; }
        uint32_t GetScreenSpaceShadowsSliceIndex() const           { return m_screen_space_shadows_slice_index; }

        // draw distance, beyond this the light is fully culled
        void SetDrawDistance(const float distance) { m_draw_distance = distance; }
        float GetDrawDistance() const              { return m_draw_distance; }

        // shadow distance, beyond this shadow maps stop being rendered for this light
        void SetShadowDistance(const float distance) { m_distance_shadows = distance; }
        float GetShadowDistance() const              { return m_distance_shadows; }

        // volumetric distance, beyond this volumetric scattering stops being computed
        void SetVolumetricDistance(const float distance) { m_distance_volumetric = distance; }
        float GetVolumetricDistance() const              { return m_distance_volumetric; }

        // distance based effective state, directional lights are always effective
        bool IsActiveByDistance() const;
        bool IsShadowEffective() const;
        bool IsVolumetricEffective() const;

        // misc
        uint32_t GetSliceCount() const;

        // atlas
        math::Vector2 GetAtlasOffset(uint32_t slice) const { return m_atlas_offsets[slice]; }
        math::Vector2 GetAtlasScale(uint32_t slice) const  { return m_atlas_scales[slice]; }
        const math::Rectangle& GetAtlasRectangle(uint32_t slice) const { return m_atlas_rectangles[slice]; }
        void SetAtlasRectangle(uint32_t slice, const math::Rectangle& rectangle);
        void ClearAtlasRectangles();
        const math::BoundingBox& GetBoundingBox() const { return m_bounding_box; }

        // half size in meters of the near directional cascade, small scenes trade coverage for texel density
        void SetCascadeNearExtent(const float extent);
        float GetCascadeNearExtent() const { return m_cascade_near_extent; }

        // directional cascades fit the view camera and the atlas rectangles, a view that changes either refits them
        void UpdateMatrices();

    private:
        void ValidateSettings();
        void UpdateViewMatrix();
        void UpdateProjectionMatrix();
        void UpdateBoundingBox();

        // properties
        LightIntensity m_intensity       = LightIntensity::bulb_500_watt;
        float m_intensity_photometric    = 2600.0f;
        uint32_t m_flags                 = 0;
        LightType m_light_type           = LightType::Max;
        Color m_color_rgb                = Color::standard_black;
        float m_temperature_kelvin       = 0.0f;
        LightPreset m_preset             = LightPreset::custom;
        float m_range                    = 32.0f;
        float m_angle_rad                = math::deg_to_rad * 30.0f;
        float m_area_width               = 1.0f;  // area light width in meters
        float m_area_height              = 1.0f;  // area light height in meters
        std::string m_ies_file_path;
        uint32_t m_ies_slot              = 0;     // 1 based ies atlas tile, 0 for the analytic cone
        float m_ies_solid_angle          = 0.0f;  // profile integral at the current opening, in steradians
        uint32_t m_index                 = 0;
        uint32_t m_screen_space_shadows_slice_index = 0;
        math::BoundingBox m_bounding_box = math::BoundingBox::Zero;
        math::Vector3 m_far_cascade_min  = math::Vector3::Zero;
        math::Vector3 m_far_cascade_max  = math::Vector3::Zero;
        bool m_is_active_previous_frame  = false;
        uint64_t m_transform_revision    = 0; // the one the matrices and the bounds were made for
        float m_draw_distance            = 512.0f; // max distance at which light will affect objects (meters)
        float m_distance_shadows         = 64.0f;  // max distance at which shadow maps are rendered (meters)
        float m_distance_volumetric      = 32.0f;  // max distance at which volumetric scattering is computed (meters)
        float m_cascade_near_extent      = 64.0f;

        // matrices/frustums per slice/face/cascade
        std::array<math::Frustum, 6> m_frustums;
        std::array<math::Matrix, 6> m_matrix_view;
        std::array<math::Matrix, 6> m_matrix_projection;

        // atlas entries per slice/face/cascade
        std::array<math::Rectangle, 6> m_atlas_rectangles;
        std::array<math::Vector2, 6> m_atlas_offsets;
        std::array<math::Vector2, 6> m_atlas_scales;
    };
}
