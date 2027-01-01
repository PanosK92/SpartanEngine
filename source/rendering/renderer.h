/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "materials/surface_interaction.h"
#include "materials/surface_water.h"

//= INCLUDES ===================================
#include "renderer_definitions.h"
#include "../rhi/definitions.h"
#include "../math/vector2.h"
#include "../math/vector3.h"
#include "../math/vector4.h"
#include "../math/plane.h"
#include "../math/matrix.h"
#include "../commands/console/console_commands.h"
#include "../world/terrain/terrain_layer.h"
#include <array>
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>
//==============================================

namespace spartan
{
    class Material;
    class Mesh;
    class Entity;
    class Camera;
    class Light;
    class Render;
    class Water;
    struct WaterBody;
    class Font;
    class RHI_Texture;
    class RHI_Shader;
    class RHI_Buffer;
    class RHI_Sampler;
    class RHI_CommandList;
    class RHI_Viewport;
    class RHI_SyncPrimitive;
    class RHI_AccelerationStructure;
    enum class MeshType;
    namespace math
    {
        class BoundingBox;
        class Frustum;
    }

    // console variables
    extern TConsoleVar<float> cvar_aabb;
    extern TConsoleVar<float> cvar_volumes;
    extern TConsoleVar<float> cvar_picking_ray;
    extern TConsoleVar<float> cvar_grid;
    extern TConsoleVar<float> cvar_transform_handle;
    extern TConsoleVar<float> cvar_transform_snap;
    extern TConsoleVar<float> cvar_transform_snap_translate;
    extern TConsoleVar<float> cvar_transform_snap_rotate;
    extern TConsoleVar<float> cvar_transform_snap_scale;
    extern TConsoleVar<float> cvar_selection_outline;
    extern TConsoleVar<float> cvar_entity_icons;
    extern TConsoleVar<float> cvar_render_thread;
    extern TConsoleVar<float> cvar_text_3d;
    extern TConsoleVar<float> cvar_performance_metrics;
    extern TConsoleVar<float> cvar_performance_gpu_passes;
    extern TConsoleVar<float> cvar_screenshot_ui;
    extern TConsoleVar<float> cvar_screenshot_exr;
    extern TConsoleVar<float> cvar_watermark;
    extern TConsoleVar<float> cvar_watermark_interval;
    extern TConsoleVar<float> cvar_physics;
    extern TConsoleVar<float> cvar_ragdoll;
    extern TConsoleVar<float> cvar_wireframe;
    extern TConsoleVar<float> cvar_debug_view;
    extern TConsoleVar<float> cvar_bloom;
    extern TConsoleVar<float> cvar_bloom_scatter;
    extern TConsoleVar<float> cvar_mist_density;
    extern TConsoleVar<float> cvar_fog_debug;
    extern TConsoleVar<float> cvar_mist_height;
    extern TConsoleVar<float> cvar_ground_mist;
    extern TConsoleVar<float> cvar_mist_variation;
    extern TConsoleVar<float> cvar_cloud_motion;
    extern TConsoleVar<float> cvar_ssao;
    extern TConsoleVar<float> cvar_ssao_half_res;
    extern TConsoleVar<float> cvar_subsurface_scattering;
    extern TConsoleVar<float> cvar_reflection_quality;
    extern TConsoleVar<float> cvar_shadow_quality;
    extern TConsoleVar<float> cvar_ray_traced_reflections;
    extern TConsoleVar<float> cvar_ray_traced_sun_shadows;
    extern TConsoleVar<float> cvar_ray_traced_local_shadows;
    extern TConsoleVar<float> cvar_ray_traced_shadows; // compatibility for the combined console command
    extern TConsoleVar<float> cvar_split_rc_enabled;
    extern TConsoleVar<float> cvar_split_rc_ray_rate;
    extern TConsoleVar<float> cvar_split_rc_ray_mips;
    extern TConsoleVar<float> cvar_split_rc_multibounce;
    extern TConsoleVar<float> cvar_split_rc_contact;
    extern TConsoleVar<float> cvar_split_rc_specular;
    extern TConsoleVar<float> cvar_split_rc_interval;
    extern TConsoleVar<float> cvar_split_rc_previous_reflections;
    extern TConsoleVar<float> cvar_ray_traced_gi;
    extern TConsoleVar<float> cvar_ray_traced_gi_debug;
    extern TConsoleVar<float> cvar_rt_half_res;
    extern TConsoleVar<float> cvar_path_tracing;
    extern TConsoleVar<float> cvar_path_tracing_bounces;
    extern TConsoleVar<float> cvar_path_tracing_denoise;
    extern TConsoleVar<float> cvar_restir_pt;
    extern TConsoleVar<float> cvar_restir_pt_scale;
    extern TConsoleVar<float> cvar_restir_pt_async;
    extern TConsoleVar<float> cvar_restir_pt_emissive_pool;
    extern TConsoleVar<float> cvar_restir_pt_reference;
    extern TConsoleVar<float> cvar_motion_blur;
    extern TConsoleVar<float> cvar_depth_of_field;
    extern TConsoleVar<float> cvar_depth_of_field_blades;
    extern TConsoleVar<float> cvar_depth_of_field_squeeze;
    extern TConsoleVar<float> cvar_film_grain;
    extern TConsoleVar<float> cvar_lens_rain;
    extern TConsoleVar<float> cvar_vhs;
    extern TConsoleVar<float> cvar_chromatic_aberration;
    extern TConsoleVar<float> cvar_dithering;
    extern TConsoleVar<float> cvar_sharpness;
    extern TConsoleVar<float> cvar_tonemapping;
    extern TConsoleVar<float> cvar_antialiasing_upsampling;
    extern TConsoleVar<float> cvar_dlss_reactivity;
    extern TConsoleVar<float> cvar_ray_reconstruction;
    extern TConsoleVar<float> cvar_hdr;
    extern TConsoleVar<float> cvar_gamma;
    extern TConsoleVar<float> cvar_vsync;
    extern TConsoleVar<float> cvar_frame_generation;
    extern TConsoleVar<float> cvar_variable_rate_shading;
    extern TConsoleVar<float> cvar_mesh_shaders;
    extern TConsoleVar<bool>  cvar_visibility_buffer;
    extern TConsoleVar<float> cvar_resolution_scale;
    extern TConsoleVar<float> cvar_dynamic_resolution;
    extern TConsoleVar<float> cvar_resolution_output_match_viewport;
    extern TConsoleVar<float> cvar_hiz_occlusion;
    extern TConsoleVar<float> cvar_tessellation_gpu_driven;
    extern TConsoleVar<float> cvar_meshlet_cull_skinned;
    extern TConsoleVar<float> cvar_meshlet_visualize;
    extern TConsoleVar<float> cvar_cluster_visualize;
    extern TConsoleVar<float> cvar_cluster_visualize_cap;

    enum class Renderer_SecondaryViewMode
    {
        Solid,
        Wireframe,
        Vertices
    };

    // what fills the pixels the previewed asset does not cover, the sky keeps lighting the asset
    // either way, this only replaces what is visible so a wireframe has something to read against
    enum class Renderer_SecondaryViewBackdrop
    {
        Sky,
        Charcoal,
        Slate,
        Paper,
        Max
    };

    // how a sequencer title card is laid out and animated over the final image
    enum class CinematicTitleStyle : uint8_t
    {
        Plain,   // centered lines with a drop shadow
        Trailer, // wide tracked capitals that slowly track out, an accent kicker above, a rule and a tagline below
        Legend   // left aligned caption card: tracked kicker, headline, body lines, slides in from the left
    };

    struct CinematicTitle
    {
        const char* text        = nullptr; // first line is the headline, later lines are the tagline or body
        const char* kicker      = nullptr; // small tracked line above the headline, may be empty
        math::Vector2 position  = math::Vector2(0.5f, 0.5f); // screen fractions, the center for plain and trailer, the top left for legend
        math::Vector3 color     = math::Vector3::One;
        math::Vector3 accent    = math::Vector3(0.95f, 0.62f, 0.25f);
        CinematicTitleStyle style = CinematicTitleStyle::Plain;
        bool large              = true;
        float age               = 0.0f; // seconds since the title appeared
        float remaining         = 0.0f; // seconds until it is gone
        float fade              = 0.5f; // seconds of the entry and exit animation
    };

    // What moves while a photo of the paused game is exposed. The scene itself holds still, so none of
    // this reaches the velocity buffer that temporal filters read.
    struct PhotoMotion
    {
        static constexpr uint32_t body_max = 63; // the shader's first slot is the world itself
        static constexpr float frame_time  = 1.0f / 60.0f; // seconds the spin of a wheel is measured over

        enum class Mode : uint32_t
        {
            Live,   // no photo, motion blur follows the game
            Off,
            Wheels, // only what spins
            Full
        };

        struct Body
        {
            uint64_t roots[2]      = {}; // everything under these entities moves with it
            math::Vector3 position = math::Vector3::Zero; // it turns about this point
            math::Vector3 linear   = math::Vector3::Zero; // m/s
            math::Vector3 angular  = math::Vector3::Zero; // rad/s about a world axis
        };

        Mode mode                     = Mode::Live;
        float shutter                 = 1.0f / 60.0f;
        // a camera that rides with a car holds still relative to it, through its travel and its turn about the pivot
        math::Vector3 camera_velocity = math::Vector3::Zero;
        math::Vector3 camera_angular  = math::Vector3::Zero;
        math::Vector3 camera_pivot    = math::Vector3::Zero;
        std::vector<Body> bodies;
    };

    namespace Renderer
    {
        void SetPhotoMotion(const PhotoMotion& motion);
        const PhotoMotion& GetPhotoMotion();
        void SetSurfaceWater(const SurfaceWater& water);
        const SurfaceWater& GetSurfaceWater();
        void SetLensWater(const LensWater& water);
        const LensWater& GetLensWater();
        void SetSurfaceInteraction(const SurfaceInteraction& interaction);
        const SurfaceInteraction& GetSurfaceInteraction();
        void SetEditorSelection(const std::vector<uint64_t>& entities, int instance);
        std::vector<Entity*> GetEditorSelection();
        int GetEditorSelectedInstance();
        // what gameplay points at, outlined while playing in place of the editor selection, 0 clears it
        void SetGameplayHighlight(uint64_t entity_id);
        Entity* GetGameplayHighlight();

        // one ring_radii_m and cell_size_m entry per lod ring, the renderer assumes three rings ordered near to far
        struct GpuScatterParams
        {
            float ring_radii_m[3]    = { 30.0f, 120.0f, 500.0f };
            float cell_size_m[3]     = { 0.25f, 0.6f, 1.2f };
            float height_min         = 0.0f;
            float height_max         = 400.0f;
            float max_slope_deg      = 45.0f;
            float min_slope_deg      = 0.0f;
            // signed exponent on the slope position inside the band, positive favours the steep end,
            // negative the flat end, 0 is uniform, mirrors the cpu placer
            float slope_bias         = 0.0f;
            // metres above height_min over which the density ramps in, 0 is a hard floor
            float height_fade        = 0.0f;
            float biome_min_weight   = 0.2f;
            uint32_t mask_channel    = 0;    // which prop mask channel gates the slot, 0 grass, 1 trees, 2 rocks
            // ground type gate, bit i allows surface layer i, 0 allows every layer. the dominant layer
            // arrives in the prop mask alpha, so this needs the mask bound even with no biome channel
            uint32_t ground_mask     = 0;
            float density            = 1.0f;
            float size_min           = 0.8f; // world scale on the mesh, one roll per instance inside the range
            float size_max           = 1.2f;
            // fraction of the material each instance samples, every instance takes a different patch of
            // it. 0 leaves the mesh uv alone, which is what grass needs, its uv is the blade gradient
            float uv_patch           = 0.0f;
            // degrees of random lean away from the surface normal, a solid instance that sits perfectly
            // flat reads as a sticker. grass wants 0, it takes its bend from the wind instead
            float tilt_deg           = 0.0f;
            float height_bake_min    = 0.0f; // remap 0-1 height preview to world y
            float height_bake_max    = 1.0f;
            // metres added to the seating height, negative pushes the instance into the ground
            float surface_offset     = 0.0f;
            // Stone chips keep their size and position as the camera passes. Sink is
            // measured along the surface normal as a fraction of final mesh scale.
            bool solid               = false;
            float sink               = 0.0f;
            // patch clustering, real ground cover grows in pockets rather than spread evenly, and
            // emptying most of the ring is what lets the same budget run thick inside what is left.
            // a size of 0 turns the whole thing off and scatters evenly
            float patch_size_m       = 0.0f;  // pocket scale in metres
            float patch_coverage     = 0.45f; // fraction of the eligible ground the pockets take
            float patch_edge         = 0.35f; // 0 is a hard boundary, 1 is a wide fringe
            // take the complement of the field, for a slot that belongs on the ground the pockets
            // left bare. it only lines up if both slots use the same patch_size_m
            bool patch_invert        = false;
            uint32_t habitat         = 0;     // 0 everywhere, 1 woodland, 2 grove, 3 scrub (matches TerrainScatterLayer::habitat)
            float sea_level          = 0.0f;  // world-space sea level for habitat altitude gating
            math::Vector2 terrain_extent_m = math::Vector2(6144.0f, 6144.0f);
            math::Vector4 terrain_world_mapping = math::Vector4::Zero; // xy min xz, zw 1/size
        };

        // everything the terrain surface evaluator needs, pushed by the Terrain component
        // the layer materials are registered as a contiguous block in the bindless table so the
        // shader can walk them from a single base index
        struct TerrainParams
        {
            Material*    surface    = nullptr;
            RHI_Texture* map_a      = nullptr;
            RHI_Texture* map_b      = nullptr;
            RHI_Texture* height_map = nullptr;
            RHI_Texture* detail_table = nullptr; // see tex_terrain_detail_table
            RHI_Texture* detail_atlas = nullptr;
            uint32_t detail_subdivisions = 0;

            std::array<Material*, terrain_layer_max>        layer_materials{};
            std::array<TerrainLayerRule, terrain_layer_max> layer_rules{};

            math::Vector4 world_mapping = math::Vector4::Zero; // xy = world min xz, zw = 1 / world size xz
            float sea_level             = 0.0f;
            float snow_level            = 400.0f;
            float snow_amount           = 1.0f;
            float wetness               = 0.0f;
            float blend_height          = 0.35f; // metres of ground that creep over an intersecting surface
            uint32_t quality            = 3; // top n layers sampled per pixel, matches Terrain's own default
            uint32_t debug_view         = 0; // TerrainDebugView, 0 is off
        };

        // core
        void Initialize();
        void Shutdown();
        void Tick();

        // dedicated render thread pipeline
        void PrepareFrame(bool& out_can_run_async);
        void BeginRenderThreadHandoff();
        void ExecuteFrame(bool with_ui_snapshot);
        void FlushRenderThread();

        // debug primitives (duration: 0 = one frame, > 0 = seconds, FLT_MAX = forever)
        void DrawLine(const math::Vector3& from, const math::Vector3& to, const Color& color_from = Color::standard_renderer_lines, const Color& color_to = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawTriangle(const math::Vector3& v0, const math::Vector3& v1, const math::Vector3& v2, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawTriangleFilled(const math::Vector3& v0, const math::Vector3& v1, const math::Vector3& v2, const Color& color);
        void DrawBox(const math::BoundingBox& box, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawCircle(const math::Vector3& center, const math::Vector3& axis, const float radius, uint32_t segment_count, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawSphere(const math::Vector3& center, float radius, uint32_t segment_count, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawDirectionalArrow(const math::Vector3& start, const math::Vector3& end, float arrow_size, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawPlane(const math::Plane& plane, const Color& color = Color::standard_renderer_lines, float duration_sec = 0.0f);
        void DrawString(const char* text, const math::Vector2& position_screen_percentage);

        void SetPresentInRenderer(bool enabled);
        void SetFrameCompletion(RHI_SyncPrimitive* timeline, uint64_t value);
        bool HasCompletedFirstFrame();
        bool CanCompleteFirstFrame();
        void NotifyFirstFrameCompleted();
        void EndXrFrame();

        // misc
        void SetStandardResources(RHI_CommandList* cmd_list = nullptr);
        // Called after world entities and resources have been released.
        void ResetWorldGeometry();
        void ResetSceneChanges();
        void InvalidateMaterialList();
        bool OwnsMaterialSlot(const Material* material);
        bool HaveMaterialsChangedThisFrame();
        bool HaveLightsChanged();
        bool HavePathTracingLightsChanged();
        uint64_t GetFrameNumber();
        // A single display-referred copy for the editor's comparison slider.
        void SetFrameReference(bool capture);
        void SetCleanView(bool enabled);
        RHI_Texture* GetFrameReference();
        bool Screenshot();
        bool Screenshot(const std::string& file_path);
        bool ScreenshotRestirRadiance(const std::string& file_path, bool specular);
        bool ScreenshotSecondary(
            const std::string& file_path
        );
        // png encodes still running on the thread pool, a frame sequence waits on this so staging buffers cannot pile up
        uint32_t GetScreenshotSavesInFlight();
        // screenshots whose file never appeared on disk since startup, a frame sequence compares this before and after
        uint32_t GetScreenshotSaveFailures();
        // screenshots skip text and editor overlays, for cinematic frame sequences
        void SetCleanCapture(bool enabled);
        // Bypass checkerboard sampling during playback without changing the saved preference.
        void SetForceFullRateReflections(bool enabled);
        void SetGiProbeSpacingOverride(uint32_t pixels);
        // sequencer overlay over the final image and screenshots: fade 0..1 towards a color, letterbox bars
        // for an aspect ratio (0 is off), set every frame it should show and cleared with zeros
        void SetCinematicOverlay(float fade, const math::Vector3& fade_color, float letterbox_aspect);
        // title text, kept in clean captures unlike every other text, position is the center in screen fractions
        void DrawCinematicText(const char* text, const math::Vector2& position_screen_percentage, float alpha, bool large, const math::Vector3& color);
        // a styled title card, animated from its age and remaining time
        void DrawCinematicTitle(const CinematicTitle& title);
        // the next frame is a hard cut, temporal history and motion vectors must not bridge it
        void NotifyCameraCut();
        // with r.screenshot_ui set, the editor records its final ui frame into this target, null when no such capture is pending
        RHI_Texture* GetUiScreenshotTarget(uint32_t width, uint32_t height);
        void SetUiScreenshotRecorded();
        // replay the same viewport and ui into the sdr base and, for an ultra hdr jpeg, its matching hdr image
        RHI_Texture* GetViewportUiScreenshotTarget(uint32_t width, uint32_t height, RHI_Texture*& hdr_target);
        // rect is the viewport area of the target in pixels, the saved image is cropped to it
        void SetViewportUiScreenshotRecorded(const math::Rectangle& rect);
        // the sdr tonemap of the frame a pending screenshot captured, srgb encoded, the editor shows it in place of an hdr frame
        // when it replays its ui for the capture, null when the frame on screen is sdr already
        RHI_Texture* GetScreenshotSdrFrame();
        // The UI supplies only a draw callback. The renderer owns capture requests and targets.
        enum class UiReplayContent : uint8_t
        {
            Window, // everything in the window, as it is on screen
            Game    // the 3d view and the game's ui, filling the target
        };
        using UiReplay = std::function<bool(const char* name, RHI_Texture* target, bool sdr, UiReplayContent content)>;
        void CaptureUi(uint32_t width, uint32_t height, const math::Rectangle& frame_rect, const UiReplay& replay);
        // records the plain scene when a video frame is due and the ui was not drawn, such as in a minimized window
        void CaptureWithoutUi();
        bool CanRecordVideo();

        // returns the entry index, or uint32_max when the frame budget is full, a null render writes an identity uv transform
        // is_ui grants access to reserved entries so scene/outline draws cannot starve presentation
        uint32_t WriteDrawData(const math::Matrix& transform, const math::Matrix& transform_previous = math::Matrix::Identity, uint32_t material_index = 0, const Render* render = nullptr, bool is_ui = false);
        // gpu scatter, camera relative rings populated on the gpu with no entities behind them, slot 0
        // is grass and the higher slots are micro detail, the caller keeps ownership of the mesh,
        // material and heightmap and must outlive the renderer's use
        void EnableGpuScatter(
            uint32_t slot,
            Mesh* mesh,
            Material* material,
            RHI_Texture* terrain_heightmap,
            const GpuScatterParams& params,
            RHI_Texture* terrain_prop_mask = nullptr
        );
        void DisableGpuScatter(uint32_t slot);
        void DisableGpuScatter();
        bool IsGpuScatterEnabled();

        // terrain surface, the Terrain component keeps ownership of the materials and maps and must outlive their use
        void SetTerrain(const TerrainParams& params);
        void ClearTerrain(Material* surface);
        // sub-rectangle writes recorded on the next frame's upload list, the caller never waits on the gpu
        void QueueTextureRegionUpload(const std::shared_ptr<RHI_Texture>& texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void* data);

        // fft ocean, the water component stays the owner of the simulation parameters and must outlive its use
        void EnableOcean(
            Water* water,
            bool spectrum_dirty
        );
        void DisableOcean(Water* water);
        bool IsOceanEnabled();
        // bounded water, pools and tanks that share the spectrum and the wake field of the sea
        void SetWaterBody(const WaterBody& body);
        void RemoveWaterBody(const Water* owner);
        // the sea or any bounded water, a cheap test before the queries below
        bool HasWater();
        // the calm surface and the moving one above or below a world position, a pool wins over the sea around it
        // depth is the one of the pool, the sea reports a large one
        bool GetWaterLevel(const math::Vector3& position, float& level);
        bool GetWaterHeight(const math::Vector3& position, float& height, float* depth = nullptr);
        const Water* GetActiveOcean();
        // world space wave height at (x, z) from the readback of the gpu displacement, false when no ocean is active
        bool GetOceanHeight(const float x, const float z, float& height);
        // the calm sea surface, false when no ocean is active, a cheap test before the wave queries
        bool GetOceanSeaLevel(float& sea_level);
        // thickness of the shore swash sheet over the sand at (x, z), zero where it is not running
        float GetOceanSwashDepth(const float x, const float z);

        // viewport
        const RHI_Viewport& GetViewport();
        void SetViewport(float width, float height);
        bool RequestSecondaryView(
            Entity* camera_entity,
            Entity* render_root,
            uint32_t width,
            uint32_t height,
            Renderer_SecondaryViewMode mode =
                Renderer_SecondaryViewMode::Solid,
            Renderer_SecondaryViewBackdrop backdrop =
                Renderer_SecondaryViewBackdrop::Sky
        );
        RHI_Texture* GetSecondaryViewOutput();
        bool IsSecondaryViewReady();
        // true only while the frame currently being recorded belongs to a secondary view
        bool IsSecondaryViewActive();

        // street lamps past the reach of their real lights, see distant_lamp.hlsl
        struct DistantLampLight
        {
            Color color          = Color::standard_white;
            float intensity      = 0.0f; // radiant intensity of one lamp, 0 draws nothing
            float range          = 0.0f;
            float angle          = 0.0f; // half angle of the cone below the lantern
            float fade_start     = 0.0f; // the real light is whole up to here and gone at the end
            float fade_end       = 0.0f;
            math::Vector3 fade_eye = math::Vector3::Zero;
        };
        void SetDistantLamps(std::vector<math::Vector4>&& lanterns);
        void SetDistantLampLight(const DistantLampLight& light);

        // the lights of a car, all that is left of one far away, see distant_car.hlsl
        struct DistantCar
        {
            math::Vector3 position;
            float strength = 0.0f;
            math::Vector3 forward;
            float look = 0.0f; // a random number that picks its colours, plus one while it brakes
        };
        void SetDistantCars(const std::vector<DistantCar>& cars);
        // the active view renders both eyes, a secondary view never does
        bool IsStereoView();
        // ray traced shadows are live this frame, the shadow atlas is neither rendered nor read
        bool IsRestirActive();
        bool IsRayTracedGiActive();
        bool IsRayTracedReflectionsActive();
        bool IsRayTracedShadowsActive();
        void InvalidateSecondaryView();
        // a capture is waiting on a secondary render, issuing a new request would change what it grabs
        bool IsSecondaryScreenshotPending();
        uint64_t GetSecondaryViewGeneration();
        uint64_t GetSecondaryViewRequestGeneration();
        Renderer_SecondaryViewMode GetSecondaryViewMode();

        // resolution render
        const math::Vector2& GetResolutionRender();
        const math::Vector2& GetResolutionRenderRequested();
        void SetResolutionRender(uint32_t width, uint32_t height, bool recreate_resources = true);

        // resolution output
        const math::Vector2& GetResolutionOutput();
        void SetResolutionOutput(uint32_t width, uint32_t height, bool recreate_resources = true);
        float GetResolutionScale();
        uint32_t GetScaledDimension(uint32_t dimension, float scale = -1.0f);
        Renderer_AntiAliasing_Upsampling GetActiveUpscaler();

        // force render target recreation (e.g. when xr stereo mode changes)
        void RecreateRenderTargets();
        void ResetTaauHistory();

        // get all
        std::array<std::shared_ptr<RHI_Texture>, static_cast<uint32_t>(Renderer_RenderTarget::max)>& GetRenderTargets();
        std::array<std::shared_ptr<RHI_Shader>, static_cast<uint32_t>(Renderer_Shader::max)>& GetShaders();
        std::array<std::shared_ptr<RHI_Buffer>, static_cast<uint32_t>(Renderer_Buffer::Max)>& GetStructuredBuffers();
        std::array<std::shared_ptr<RHI_Sampler>, static_cast<uint32_t>(Renderer_Sampler::Max)>& GetSamplers();
        std::array<RHI_Texture*, rhi_max_array_size>& GetBindlessMaterialTextures();

        // get individual
        Camera* GetViewCamera();
        RHI_Texture* GetRenderTarget(const Renderer_RenderTarget type);
        RHI_Shader* GetShader(const Renderer_Shader type);
        RHI_Buffer* GetBuffer(const Renderer_Buffer type);
        RHI_Texture* GetStandardTexture(const Renderer_StandardTexture type);
        RHI_AccelerationStructure* GetTopLevelAccelerationStructure();
        void DestroyAccelerationStructures();

        // cluster shading telemetry, last frame's count of clusters that exceeded CLUSTER_MAX_LIGHTS
        uint32_t GetClusterOverflowCount();

        // Completed main-view GPU cull. Instances count submitted cluster ranges, not unique entities.
        struct GeometryStats
        {
            uint32_t instances = 0;
            uint32_t meshlets = 0;
            uint32_t triangles = 0;
            float culled_percent = -1.0f;
            bool valid = false;
        };
        GeometryStats GetGeometryStats();

        std::shared_ptr<Mesh>& GetStandardMesh(const MeshType type);
        std::shared_ptr<Font>& GetFont(Renderer_Font font = Renderer_Font::Standard);
        std::shared_ptr<Material>& GetStandardMaterial();
        void ClearMaterialTextureReferences();
        void UpdateFrameConstantBuffer();
        void UpdateFrameCb_CameraAndProjectionHistory();
        void UpdateFrameCb_ProjectionJitter();
        void UpdateFrameCb_ViewProjectionAndCameraFields();
        void UpdateFrameCb_ScalarFields();
        void UpdateFrameCb_ClusterLighting();
        void UpdateFrameCb_ShadowBits();
        void UpdateFrameCb_FeatureBits();
        void UpdateFrameCb_StereoXr();
        void UpdateFrameCb_RadialBlurHubs();
        void UpdatePhotoMotion();
        void UpdateFrameCb_VegetationInteraction();
        void UpdateFrameCb_TerrainDeformation();
        bool IsTerrainDeformationReady();
        void UpdateFrameCb_OceanWake();
        bool IsOceanWakeReady();
        bool IsTerrainDetailReady();
        bool SetResolution(math::Vector2& current, uint32_t width, uint32_t height, bool recreate_resources, bool create_render, bool create_output, const char* label);

        // resources
        void CreateBuffers();
        void CreateFrameResources(uint32_t index);
        void EnsureCullingBufferCapacity(uint32_t draws, uint64_t instances, uint64_t meshlets, uint64_t impostors);
        void CreateShaders();
        void TickShaderGroups();
        void CreateSamplers();
        void CreateRenderTargets(const bool create_render, const bool create_output, const bool create_dynamic);
        // sized to the car's atlas, surface is one float per texel and micro two, null leaves them empty
        void CreateCarRainTargets(uint32_t width, uint32_t height, const float* surface);
        void EnsureScreenshotTargets();
        void UpdateOptionalRenderTargets();
        void CreateFonts();
        void CreateStandardMeshes();
        void CreateStandardTextures();
        void CreateStandardMaterials();

        // passes - core
        bool IsPathTracingActive();
        uint32_t GetPathTracingSampleCount();
        bool IsPathTracingDenoised();
        void ResetPathTracing();
        void Pass_PathTracing(bool sky_changed);
        void ProduceFrame();
        void UpdateSkysphereConvergenceState();
        void Pass_ComputeBatchA(
            bool update_skysphere,
            RHI_SyncPrimitive* upload_timeline = nullptr,
            uint64_t upload_value              = 0
        );
        void Pass_GraphicsPhase1_Geometry(bool cull_prepared_async, bool scatter_prepared_async);
        bool Pass_ComputeBatchB(bool include_gi, bool trace_shadows_on_graphics);
        bool Pass_ReSTIR_CopyGBuffer();
        void Pass_ReSTIR_WithHistory(bool use_current_copy);
        void Pass_GraphicsPhase2_ShadowsAndRT();
        void ProduceFrame_PerEye(
            uint32_t eye,
            uint32_t eye_layer,
            bool early_work_recorded,
            bool clouds_prepared_early,
            bool reflections_shaded_early = false,
            bool water_visible = true,
            bool rt_gi_async = false,
            RHI_SyncPrimitive* compute_b_timeline = nullptr,
            uint64_t compute_b_value = 0,
            RHI_SyncPrimitive* rt_gi_timeline = nullptr,
            uint64_t rt_gi_value = 0
        );
        void Pass_VariableRateShading();
        void Pass_ShadowMaps();
        bool Pass_ShadowMaps_GpuDriven();
        void Pass_HiZ_BuildFromDepth(RHI_Texture* tex_hiz);
        bool Pass_Water_Visibility();
        void Pass_TessellatedCull(bool late);
        void Pass_IndirectCull(bool late);
        void Pass_IndirectCull_Meshlets(bool late);
        void Pass_CullPhase(uint32_t mode);
        void Pass_Cull_Early();
        void Pass_Cull_Late();
        void Pass_Visibility(bool late);
        void Pass_GBuffer(const bool is_transparent_pass, const bool submit_before_scatter = false);
        void Pass_SkidMarks();
        void Pass_Material_Resolve(const bool clear_targets = true, const bool scatter_cleared = false);
        void Pass_GBuffer_Indirect(const bool clear_targets = true);
        void Pass_GBuffer_TessellatedAndTransparent(const bool is_transparent_pass);
        void Pass_Transparent(uint32_t eye, uint32_t eye_layer = rhi_all_mips);
        // the motion ids and depth of the glass of moving bodies, for the blur of a photo
        void Pass_PhotoGlass();
        void Pass_MeshletVisualize();
        void Pass_ScreenSpaceAmbientOcclusion();
        void Pass_Reflections_Ssr(uint32_t eye_layer, RHI_Texture* output, bool checkerboard);
        void Pass_Reflections_Snapshot();
        void Pass_Reflections_Trace(uint32_t eye_layer = rhi_all_mips);
        void Pass_Reflections_Shade(uint32_t eye_layer = rhi_all_mips);
        void Pass_Reflections_Denoise(uint32_t eye_layer = rhi_all_mips);
        void Pass_Reflections_Apply(uint32_t eye_layer = rhi_all_mips);
        bool Pass_RayTracedShadows();
        void Pass_Denoise_RayTracedShadows();
        void Pass_RayTracedGI(const std::function<void()>& before_integrate = {});
        void Pass_ReSTIR_PathTracing();
        void Pass_ReSTIR_TraceInitial(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* tex_skysphere, RHI_Texture* const* reservoirs, uint32_t width, uint32_t height);
        void Pass_ReSTIR_Temporal(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* const* reservoirs, RHI_Texture* const* reservoirs_prev, uint32_t dispatch_x, uint32_t dispatch_y);
        bool Pass_ReSTIR_SpatialPair(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* const* reservoirs, RHI_Texture* const* reservoirs_spatial, uint32_t dispatch_x, uint32_t dispatch_y);
        void Pass_ReSTIR_SwapReservoirs();
        void Pass_ReSTIR_SwapGBufferHistory();
        void Pass_ReSTIR_Denoising();
        void Pass_ScreenSpaceShadows();
        void Pass_Skysphere();
        void Pass_Skysphere_SH_Project();
        void Pass_Clouds_Render(uint32_t eye_layer);
        void Pass_Clouds_Temporal(uint32_t eye_layer);
        void Pass_Clouds_Composite(uint32_t eye_layer, RHI_Texture* tex_scene);
        void Pass_Clouds_Environment();
        bool Pass_Clouds_Prepare(uint32_t eye_layer);
        void Pass_Clouds(uint32_t eye_layer, bool last_eye);
        // passes - lighting
        void Pass_LightClusterAssign();
        void Pass_LightClusterVisualize();
        void Pass_LightFlares(uint32_t eye_layer = rhi_all_mips);
        void Pass_DistantLamps(uint32_t eye_layer = rhi_all_mips);
        void UploadDistantLamps();
        void Pass_DistantCars(uint32_t eye_layer = rhi_all_mips);
        void UploadDistantCars();
        void Pass_Fog(uint32_t eye);
        void Pass_Fog_Composite(uint32_t eye_layer = rhi_all_mips);
        void Pass_Light(const bool is_transparent_pass, uint32_t eye_layer = rhi_all_mips);
        void Pass_Light_Subsurface(uint32_t eye_layer = rhi_all_mips);
        void Pass_Light_Composition(const bool is_transparent_pass, uint32_t eye_layer = rhi_all_mips);
        bool SupportsSplitRc();
        bool WantsSplitRc();
        bool WantsSsao();
        void ReleaseSplitRc();
        void Pass_SplitRc(uint32_t instances);
        void Pass_SplitRcDiagnostic();
        void Pass_Light_Ibl(const bool is_transparent_pass, uint32_t eye_layer = rhi_all_mips);
        bool Pass_Lut_BrdfSpecular();
        bool Pass_Lut_AtmosphericScattering();
        bool Pass_CloudNoise();
        // passes - particles
        void Pass_Particles_Simulate();
        void Pass_Particles_Render();
        void Pass_Particles();
        // passes - gpu procedural grass
        // runs the placement compute + indirect args build, the draw is folded into the g-buffer pass via Pass_Grass_Draw
        bool HasActiveGpuScatter();
        void Pass_Grass_Populate();
        void Pass_Grass_Interaction();
        // returns true when it cleared the g-buffer, which it only does when asked to and at least one slot drew
        bool Pass_Grass_Draw(const bool clear_targets = false);
        // passes - transient deflection of grass, shrubs and low branches by cars, people and any other interactor
        void Pass_Vegetation_Interaction();
        // passes - tire ruts, uploads the cpu field the terrain tessellation and the g-buffer read
        void Pass_TerrainDeformation();
        // passes - interactive ocean wake, uploads the cpu wave field the water surface reads
        void Pass_OceanWake();
        // passes - wind field
        void Pass_WindField();
        // passes - water on the occupied car
        void Pass_CarRain();
        // passes - fft ocean
        void Pass_Ocean();
        bool ResolveOceanHeightReadback(
            uint32_t readback_index
        );
        void ResetOceanHeightReadback();
        // passes - debug/editor
        void Pass_Grid(RHI_Texture* tex_out);
        void Pass_Lines(RHI_Texture* tex_out);
        void Pass_DebugTriangles(RHI_Texture* tex_out);
        void Pass_Outline(RHI_Texture* tex_out);
        void Pass_Icons(RHI_Texture* tex_out);
        void Pass_Text(RHI_Texture* tex_out, const bool display_encoded, const bool cinematic_only = false);
        // asset preview backdrop and wireframe recolour, secondary views only
        void Pass_PreviewStudio(RHI_Texture* tex_out);
        // passes - post-process
        void Pass_PostProcess(uint32_t eye_layer = rhi_all_mips);
        void Pass_PostProcess_Color(RHI_Texture*& tex_in, RHI_Texture*& tex_out, uint32_t eye_layer);
        void Pass_PostProcess_EditorOverlays(RHI_Texture* tex_out);
        void Pass_PostProcess_DisplayEffects(RHI_Texture*& tex_in, RHI_Texture*& tex_out, bool apply_dithering = true, bool force_sdr = false);
        void Pass_Tonemap(RHI_Texture* tex_in, RHI_Texture* tex_out, bool force_sdr = false, bool output_linear = false);
        void Pass_Bloom(RHI_Texture* tex_in, RHI_Texture* tex_out);
        void Pass_AA_Upscale(uint32_t eye_layer = rhi_all_mips);
        void Pass_Upscaler_Reactivity(uint32_t eye_layer);
        void Pass_AutoExposure(RHI_Texture* tex_in, RHI_Texture* depth = nullptr, uint32_t eye_layer = rhi_all_mips);
        // passes - utility
        void Pass_Blit(RHI_Texture* tex_in, RHI_Texture* tex_out, const bool gpu_timing = true);
        void Pass_Downscale(RHI_Texture* tex, const Renderer_DownsampleFilter filter);
        void Pass_Blur(RHI_Texture* tex_in, RHI_Texture* tex_blur, const float radius, const uint32_t mip = rhi_all_mips);
        // restir denoising fallback, history clear plus blit raw to denoised
        void Pass_BlitRestirFallback(RHI_Texture* tex_raw, RHI_Texture* tex_denoised);

        // event handlers
        void OnFullScreenToggled();

        // bindless
        void UpdateMaterials();
        void UpdateLights();
        void UpdateBoundingBoxes();

        // misc
        void AddLinesToBeRendered();
        void UpdatePersistentLines();
        void SetCommonTextures(uint32_t eye_layer = rhi_all_mips, bool bind_ssao = true);
        void DestroyResources();
        void UpdateShadowAtlas();

        // live ray-tracing blas update progress for the on-screen osd
        struct BlasStatus
        {
            uint32_t built_this_frame   = 0;
            uint32_t refit_this_frame   = 0;
            uint32_t remaining          = 0;
            uint32_t total              = 0;
            uint32_t compacting_pending = 0;
            uint32_t session_built      = 0;
            uint32_t session_total      = 0;
            bool active                 = false;
        };
        BlasStatus GetBlasStatus();

        // tick helpers
        void TickRecreateOptionalRenderTargetsIfNeeded();
        void TickUpdateHiZSuppressionState();
        // must run before UpdateDrawCalls, it assigns the material indices the draw data carries
        void TickUploadMaterials();
        void TickUploadBindlessDependencies(bool indirect_upload_pending = false, std::future<void>* draw_upload = nullptr);
        void TickAdvanceFrameConstantBufferRing();
        void TickLogClusterOverflowRateLimited();
        void Pass_Screenshot(RHI_Texture* tex_pre_tonemap);
        void Pass_ScreenshotXr();
        void Pass_XrMirror();
        void FinalizeScreenshotReadback();
        void UpdateDrawCalls(std::future<void>* rt_candidates = nullptr);
        void UpdateDrawCalls_ResetCounts();
        void UpdateDrawCalls_CollectAndSort();
        void UpdateDrawCalls_BuildPrepass();
        void UpdateDrawCalls_BuildIndirectAndCullTasks();
        void UpdateAccelerationStructures(RHI_SyncPrimitive* upload_timeline = nullptr, uint64_t upload_value = 0);
        // fills EmissiveTriangles from lod 0 of every emissive render, area weighted with a prefix sum so restir can sample in o(log n)
        void BuildEmissiveTriangleNeePool();
        void ReleaseRestirCpuResources();
        void EnsureEmissiveTriangleCapacity(uint32_t count);
        RHI_Buffer* EnsureBufferCapacity(const Renderer_Buffer type, const uint32_t stride, const uint32_t count, const char* name);
        void RotateFrameBuffers();
    }
}
