/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===================================
#include "renderer.h"
#include "resources/buffers.h"
#include "../rhi/device.h"
#include "../rhi/vendor_technology.h"
#include "../rhi/command_list.h"
#include "../rhi/texture.h"
#include "../rhi/vertex.h"
#include "../rhi/viewport.h"
#include "../rhi/shader.h"
#include "../rhi/acceleration_structure.h"
#include "../font/font.h"
#include "../math/quaternion.h"
#include "../math/rectangle.h"
#include "../math/frustum.h"
#include "../world/terrain/terrain_deformation.h"
#include "../world/environment/ocean_wake.h"
#include <initializer_list>
#include <future>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <type_traits>
#include <tuple>
//==============================================

namespace spartan
{
    class RenderPass;
    struct ShadowSlice
    {
        Light* light;
        uint32_t slice_index;
        uint32_t resolution;
        math::Rectangle rect;
    };

    struct PersistentLine
    {
        math::Vector3 from;
        math::Vector3 to;
        Color color_from;
        Color color_to;
        double expire_time;
    };

    namespace Renderer
    {
        // One hit record per TLAS instance. ReSTIR's remap matches the initial allocation.
        // Hybrid and reference builds can grow the table to 38 MiB at 152 bytes per record.
        inline constexpr uint32_t geometry_info_capacity     = rhi_max_array_size * 4u;
        inline constexpr uint32_t geometry_info_max_capacity = geometry_info_capacity * 4u;
        RHI_Buffer* ResizeGeometryInfoBuffer(uint32_t capacity);
        void RequestDistantShadowShaders();

        // Modes that most sessions never turn on. Their shaders compile on first use.
        enum class ShaderGroup : uint8_t
        {
            Core, // everything else
            Restir,
            PathTracing,
            SplitRc,
            VirtualShadows,
            LegacyRaster,     // the depth prepass and g-buffer draws that the visibility buffer replaces
            MeshletVisualize,
            Count
        };
        void RequestShaders(ShaderGroup group);
        // True once the group can render. It only changes between frames, until then the previous mode stays on.
        bool IsShaderGroupReady(ShaderGroup group);

        // Static shadow casters share a hit record per instanced render. The camera
        // and sun direction affect only the rays, never membership of this TLAS.
        struct DistantShadowState
        {
            struct Source
            {
                uint64_t render_id, transform_revision, instance_revision, blas_address;
                uint32_t count, mask, flags;
                bool operator==(const Source&) const = default;
            };
            std::vector<Source> sources;
            std::vector<Sb_GeometryInfo> geometry;
            std::unique_ptr<RHI_AccelerationStructure> tlas;
            std::unique_ptr<RHI_Buffer> buffer;
            float start = 0.0f;
        };

        // materials whose property values alone moved in the scan HaveMaterialsChangedThisFrame last ran, they keep
        // their slot and their textures, so the upload rewrites their entries instead of repacking every material
        // empty when that scan also saw a material arrive, leave, or swap a texture
        const std::vector<Material*>& GetMaterialsWithChangedValues();
        const std::vector<Material*>& GetSceneMaterials();

        template<typename F = std::nullptr_t>
        void Pass_Compute(const char* name, Renderer_Shader shader_enum, RHI_Texture* tex_in, RHI_Texture* tex_out, F setup = nullptr);

        struct FrameResource
        {
            std::shared_ptr<RHI_Buffer> lines_vertex_buffer;
            uint32_t lines_vertex_count = 0;
            bool lines_uploaded = false;
            std::shared_ptr<RHI_Buffer> debug_triangles_vertex_buffer;
            uint32_t debug_triangles_vertex_count = 0;
            bool debug_triangles_uploaded = false;
            std::shared_ptr<RHI_Buffer> icons_vertex_buffer;
            uint32_t icons_vertex_count = 0;
            bool icons_uploaded = false;
            std::shared_ptr<RHI_Buffer> indirect_draw_args;
            std::shared_ptr<RHI_Buffer> cpu_indirect_draw_args;
            std::shared_ptr<RHI_Buffer> indirect_draw_data;
            std::shared_ptr<RHI_Buffer> triangle_dispatch_args;
            std::shared_ptr<RHI_Buffer> cull_tasks;
            std::shared_ptr<RHI_Buffer> instance_dispatch_args;
            std::shared_ptr<RHI_Buffer> geometry_readback;
            std::shared_ptr<RHI_Texture> retired_taau_history;
            std::shared_future<std::shared_ptr<RHI_Buffer>> indirect_draw_data_next; // the larger one, prepared before it is needed
            uint32_t geometry_candidates = 0;
            uint32_t meshlet_limit = 0;
            bool geometry_pending = false;
            RHI_SyncPrimitive* completion_timeline = nullptr;
            uint64_t completion_value = 0;
        };

        struct RestirState
        {
            bool cleared_restir          = false;
            bool reservoirs_initialized = false;
            uint32_t reference_mode = 0;
            bool history_invalid = true;
            // frames left with a short temporal confidence cap, set by lighting changes that keep the reservoirs
            uint32_t history_fade_frames = 0;
            // the tlas instance list changed since the reservoir history was written, the temporal pass
            // looks the cached instance slots up in the remap buffer, zero means the slots still match
            uint32_t instance_remap_count = 0;
            // the emissive pool was rebuilt with another triangle order since the history was written, history samples
            // that end on a pool index look it up in the pool remap buffer, zero means the indices still match
            uint32_t pool_remap_count = 0;
            // the gbuffer copy set written this frame, the other one holds last frame's opaque gbuffer
            uint32_t gbuffer_copy_index = 0;
            // consecutive frames that wrote a gbuffer copy, async needs last frame's copy as history
            uint32_t gbuffer_copy_frames = 0;
            // the gi ran on its own compute list this frame, image based lighting reads last frame's gi

            void Reset() { *this = RestirState(); }
        };

        struct SkyState
        {
            bool     first_frame           = true;
            bool     had_directional_light = false;
            uint32_t frames_remaining      = 0;
            bool     warmup_this_frame     = false;
            bool     state_changed_this_frame = true;
            float    warmup_blend          = 1.0f;

            // texel the cloud shadow map was last baked around and whether that bake found no shadow at all
            int32_t  cloud_shadow_anchor_x = INT32_MAX;
            int32_t  cloud_shadow_anchor_z = INT32_MAX;
            bool     cloud_shadow_clear    = false;

            void Reset() { *this = SkyState(); }
        };

        struct CloudEnvironmentState
        {
            bool     environment_dirty   = true;
            uint32_t environment_strip   = 0;
            bool     environment_baking  = false;
            bool     environment_urgent  = false; // the running bake answers a sky change, its strips run on consecutive frames
            bool     environment_ready   = false; // a complete bake of the current sky is available
            bool     motion_enabled      = true;
            Light*   light               = nullptr;
            math::Quaternion light_rotation = math::Quaternion::Identity;
            math::Vector3 sky_moon = math::Vector3::Zero;
            math::Vector3 sky_equatorial_x = math::Vector3::Zero;
            math::Vector3 wind            = math::Vector3::Zero;
            math::Vector2 seed_offset     = math::Vector2::Zero;
            float    light_intensity      = -1.0f;
            float    coverage             = -1.0f;
            double   time                 = 0.0;

            void Reset() { *this = CloudEnvironmentState(); }
        };

        struct ExposureState
        {
            Camera*      camera          = nullptr;
            RHI_Texture* history_texture = nullptr;
            bool         history_reset   = false;
            bool         was_automatic   = false;
            float        local_strength  = 0.0f;

            void Reset() { *this = ExposureState(); }
        };

        struct SurfaceWaterState
        {
            SurfaceWater frame;
            std::shared_ptr<RHI_Buffer> geometry, paint, particles, pool, links, loads, film;
            std::array<SurfaceWiper, SurfaceWater::wipers_max> previous_wipers{};
            uint32_t version = 0;
            uint32_t reset = 0;
            uint32_t dirt_version = 0;
            uint32_t wear_version = 0;
            uint32_t seed = 0;
            uint32_t command_count = 0;
            float last_rain = 0.0f;
            bool wet = false;
            bool initialized = false;
        };

        // Keep the probe layout with the history swapped for each view.
        struct RtGiHistory : TemporalPingPong
        {
            uint32_t tile_size = 0;
        };

        // pools and fountains, they share the spectrum and the wake field of the sea
        // the world owns them, so they live outside the pass state that a reset wipes
        inline std::vector<WaterBody> m_water_bodies;
        inline std::mutex m_water_bodies_mutex;
        inline std::atomic<uint32_t> m_water_body_count = 0;

        struct PassState
        {
            std::shared_ptr<RHI_Buffer> photo_motion;
            // the blur of a photo is built up over frames, see photo_motion.hlsl
            struct PhotoHistory
            {
                uint64_t view   = 0;
                uint64_t scene  = 0;
                uint32_t frames = 0;
            } photo_history;
            bool brdf_lut_produced       = false;
            uint64_t brdf_lut_shader_hash = 0;
            struct PathTracingState
            {
                std::shared_ptr<RHI_Texture> accumulation;
                std::shared_ptr<RHI_Texture> environment;
                std::string environment_path;
                float environment_scale = 0.0f;
                float environment_lux = 0.0f;
                struct Denoiser
                {
                    std::shared_ptr<RHI_Texture> motion, normal, depth, diffuse, specular, emission, diff_factor, spec_factor, input, output, spec_input, spec_output, preview;
                    uint32_t samples     = 0;
                    bool guides_valid    = false;
                    bool complete_guides = false;
                    bool preview_valid   = false;
                } denoiser;
                math::Matrix camera;
                uint64_t scene_revision = 0;
                uint64_t accumulated_revision = 0;
                uint64_t shader_hash = 0;
                uint32_t samples = 0;
                uint32_t bounces = 0;
                uint32_t phase = 0;
                uint32_t stride = 1;
                uint32_t slow_frames = 0;
                bool subsurface = false;
            } path_tracing;

            bool atmosphere_lut_produced = false;
            bool cloud_noise_produced    = false;

            bool cleared_reflections     = false;
            bool cleared_rt_reflections  = false;
            bool cleared_rt_shadows      = false;
            struct VirtualShadows
            {
                std::shared_ptr<RHI_Texture> depth;
                std::shared_ptr<RHI_Buffer> table, slots;
                math::Vector3 direction, right, depth_origin;
                uint64_t frame = 0;
                uint64_t shader_hash = 0;
                static constexpr uint32_t light = 0;
                uint32_t debug = 0;
                bool valid = false;
            } virtual_shadows;
            uint64_t sun_history_frame   = 0;
            uint64_t sun_history_id      = 0;
            bool cleared_reactivity      = false;
            bool skip_rt_trace           = false;
            RHI_VendorTechnology::ReflectionFilter reflection_filter;
            uint64_t reflections_scene_frame = 0; // frame reflections_scene was taken in
            bool depth_history_cleared = false;
            // gbuffer_depth_hiz holds a complete depth pyramid from the previous frame the early cull can test against
            bool hiz_history_valid = false;
            // The visibility readback ring belongs to the primary camera.
            uint32_t water_visibility_written = 0;
            uint32_t water_visible_hold_frames = 30;
            math::Vector3 water_view_position = math::Vector3::Zero;
            math::Vector3 water_view_forward = math::Vector3::Forward;
            // the late cull ran this frame, so the late tessellated args and the late survivor ranges are live
            bool cull_late_active = false;
            RestirState restir;

            SkyState sky;

            TemporalPingPong cloud_history;
            TemporalPingPong ssao_history;
            TemporalPingPong reactivity_history;
            RtGiHistory      rt_gi_history;
            TemporalPingPong fog_history;
            Renderer_RenderTarget fog_source = Renderer_RenderTarget::fog_scatter;
            Renderer_RenderTarget fog_water_source = Renderer_RenderTarget::fog_water_source;
            TemporalPingPong particle_volume_history;
            CloudEnvironmentState cloud_environment;

            SurfaceWaterState surface_water;

            RHI_Texture* vrs_last_cleared_texture = nullptr;

            bool                  bindless_materials_dirty = true;
            // a material in the bindless table carries a diffusion profile, the subsurface pass is skipped without one
            bool                  subsurface_profiles_present = false;
            // the subsurface pass ran for this eye, the opaque composition reads its output instead of light_diffuse
            bool                  subsurface_scattered = false;

            // one gpu scatter slot, slot 0 is grass and the rest are micro detail, they all share the
            // instance pool and the populate pass, only the mesh, the material and the rules differ
            struct GpuScatterSlot
            {
                bool             enabled    = false;
                Mesh*            mesh       = nullptr;
                Material*        material   = nullptr;
                RHI_Texture*     heightmap  = nullptr;
                RHI_Texture*     prop_mask  = nullptr;
                GpuScatterParams params;
                std::array<Sb_IndirectDrawArgs, renderer_max_gpu_scatter_lods> indirect_args_static{};
                std::array<uint32_t, renderer_max_gpu_scatter_lods> vertex_counts{};
                std::array<uint32_t, renderer_max_gpu_scatter_lods> cluster_offsets{}, cluster_counts{};
                bool             args_baked = false;
            };
            std::array<GpuScatterSlot, renderer_max_gpu_scatter_slots> gpu_scatter{};

            // the grass slot as the terrain sees it past the last ring, written by the populate pass,
            // which is the one place that knows how far the rings actually reach, see FrameBufferData
            struct GrassFar
            {
                RHI_Texture*  prop_mask = nullptr;
                math::Vector4 tint      = math::Vector4::Zero;
                math::Vector4 fade      = math::Vector4::Zero;
                math::Vector4 gate      = math::Vector4::Zero;
                math::Vector4 patch     = math::Vector4::Zero;
            };
            GrassFar grass_far;

            // World-space tire history survives scatter repopulation and camera movement.
            struct GrassInteraction
            {
                std::shared_ptr<RHI_Texture> fields[2];
                std::shared_ptr<RHI_Buffer> contacts;
                std::shared_ptr<RHI_Buffer> bodies;
                // Current/previous rendered chassis pose and fitted convex planes.
                std::array<SurfaceBody, 2> body_data{};
                math::Vector2 origins[2] = {};
                uint32_t current = 0;
                bool valid = false;
                bool previous_valid = false;
                uint64_t vehicle_id = 0;
                std::array<math::Vector3, surface_contact_max> wheel_positions{};
                std::array<bool, surface_contact_max> wheel_valid{};
            } grass_interaction;

            // transient deflection of grass, shrubs and low branches by any interactor, a spring per cell
            struct VegetationInteraction
            {
                std::shared_ptr<RHI_Texture> fields[2];
                std::shared_ptr<RHI_Buffer> interactors;
                math::Vector2 origins[2] = {};
                math::Vector4 mapping          = math::Vector4::Zero;
                math::Vector4 mapping_previous = math::Vector4::Zero;
                uint32_t current = 0;
                bool valid = false;
                bool dispatch = false;
                bool writing = false; // the field is a uav, the global srv slots must not see it
            } vegetation_interaction;

            // the air around the watched car solved as a fluid, smoke particles ride its velocity and the
            // volume march reads its density, a world space box that scrolls in whole cells
            struct ParticleFluid
            {
                std::shared_ptr<RHI_Texture> velocity[2];
                std::shared_ptr<RHI_Texture> scalar[2];
                std::shared_ptr<RHI_Texture> color[2];
                std::shared_ptr<RHI_Texture> pressure[2];
                std::shared_ptr<RHI_Texture> aux;
                std::shared_ptr<RHI_Texture> idle; // one texel, bound in place of the grid until something smokes
                std::shared_ptr<RHI_Buffer> scene;
                std::shared_ptr<RHI_Buffer> cabin; // shell of the watched car, its own copy because the grass one is only kept while grass draws
                math::Vector3 origin   = math::Vector3::Zero;
                float cell_size        = 0.0f; // zero while the fluid is not running
                uint32_t current       = 0;    // which velocity and scalar pair holds the latest step
                bool valid             = false;
                float quiet_time       = 0.0f; // wind-adjusted seconds since the last deposit
                // where each emitter was when it last fed the fluid, so a fast one deposits along its path
                std::unordered_map<uint64_t, math::Vector3> source_positions;
                // latest resolved froxel density volume from Pass_Particles_Simulate, read by Pass_Light for ground-cast shadows
                RHI_Texture* resolved_volume = nullptr;
            } particle_fluid;

            // tire ruts, the cpu field in TerrainDeformation is the source, this is its gpu mirror
            struct TerrainDeformationState
            {
                std::shared_ptr<RHI_Texture> texture;
                std::vector<TerrainDeformationUpload> uploads;
                math::Vector4 mapping = math::Vector4::Zero;
                math::Vector4 bounds  = math::Vector4::Zero;
                bool was_simulating   = false;
            } terrain_deformation;

            // interactive water on the ocean, the cpu field in OceanWake is the source, two textures so the
            // previous frame's surface stays readable for motion vectors
            struct OceanWakeState
            {
                std::shared_ptr<RHI_Texture> textures[2];
                std::vector<uint16_t> texels;
                math::Vector4 mapping          = math::Vector4::Zero;
                math::Vector4 mapping_previous = math::Vector4::Zero;
                uint32_t current          = 0;
                uint32_t upload_row_start = 0;
                uint32_t upload_row_count = 0;
                bool upload_pending       = false;
                bool was_simulating       = false;
                // the water the field is in, kept until another level is closer
                float level   = 0.0f;
                bool enclosed = false;
            } ocean_wake;

            bool          terrain_enabled = false;
            TerrainParams terrain;

            Water*        ocean                              = nullptr;
            bool          ocean_spectrum_dirty               = true;
            bool          ocean_displacement_produced        = false;
            double        ocean_update_time                  = 0.0;
            TemporalPingPong ocean_history;
            math::Vector3 ocean_wind                         = math::Vector3::Zero;

            void ResetCameraHistory()
            {
                water_visibility_written = 0;
                water_visible_hold_frames = 30;
                sun_history_id = 0;
                reflection_filter = {};
                ssao_history.Reset();
                rt_gi_history.Reset();
                fog_history.Reset();
                restir.history_invalid = true;
            }

            void ResetResolutionHistory()
            {
                water_visibility_written = 0;
                water_visible_hold_frames = 30;
                sun_history_id = 0;
                reflection_filter = {};
                cloud_history.Reset();
                cloud_environment.environment_dirty = true;
                ssao_history.Reset();
                rt_gi_history.Reset();
                fog_history.Reset();
                particle_volume_history.Reset();
                reactivity_history.Reset();
                cleared_reactivity = false;
            }

            void ResetWorld()
            {
                const bool brdf_ready = brdf_lut_produced;
                const uint64_t brdf_hash = brdf_lut_shader_hash;
                const bool atmosphere_ready = atmosphere_lut_produced;
                const bool cloud_noise_ready = cloud_noise_produced;
                *this = PassState();
                brdf_lut_produced = brdf_ready;
                brdf_lut_shader_hash = brdf_hash;
                atmosphere_lut_produced = atmosphere_ready;
                cloud_noise_produced = cloud_noise_ready;
            }

            void Reset()
            {
                *this = PassState();
            }
        };

        struct CrossQueueSync
        {
            RHI_SyncPrimitive* pending_compute_timeline       = nullptr;
            uint64_t           pending_compute_timeline_value = 0;
            // the async gi of the previous frame, it may still run while the next frame starts on graphics
            RHI_SyncPrimitive* gi_timeline       = nullptr;
            uint64_t           gi_timeline_value = 0;
            // graphics wrote a resource the in flight gi reads, the next graphics submission waits for it
            bool               gi_upload_hazard  = false;
        };

        // pass history that follows the camera of one view, it lives in PassState while that view renders
        struct ViewPassHistory
        {
            bool cleared_reflections    = false;
            bool cleared_rt_reflections = false;
            bool cleared_rt_shadows     = false;
            bool cleared_reactivity     = false;
            bool depth_history_cleared  = false;
            bool hiz_history_valid      = false;
            RestirState restir;
            TemporalPingPong cloud_history;
            TemporalPingPong ssao_history;
            TemporalPingPong reactivity_history;
            RtGiHistory      rt_gi_history;
            TemporalPingPong fog_history;
            Renderer_RenderTarget fog_source       = Renderer_RenderTarget::fog_scatter;
            Renderer_RenderTarget fog_water_source = Renderer_RenderTarget::fog_water_source;
            TemporalPingPong particle_volume_history;
            RHI_Texture* vrs_last_cleared_texture = nullptr;
        };

        // Device resources are shared; camera history, exposure and screen sized targets belong to a view.
        // While a view is inactive its renderer globals are parked here, see swap_view_state.
        struct ViewState
        {
            Cb_Frame frame = {};
            math::Matrix view_projection_previous_unjittered_left;
            math::Vector2 jitter_offset;
            math::Matrix view_projection_previous_right;
            Camera* camera = nullptr;
            ExposureState exposure;
            uint32_t temporal_frame = 0;
            float near_plane = 0.0f, far_plane = 1.0f;
            bool dirty_orthographic_projection = true;

            ViewPassHistory history;
            math::Vector2 resolution_render = math::Vector2::Zero;
            math::Vector2 resolution_output = math::Vector2::Zero;
            bool taau_reset_history         = true;
            bool hiz_suppressed             = true;
            std::vector<ShadowSlice> shadow_slices;
            uint32_t light_count            = 0;
            uint32_t volumetric_light_count = 0;
            uint32_t frame_resource_index   = 0;
        };
        ViewState& view();
        void BindSplitRc(RenderPass& pass, bool transparent);
        Camera* GetViewCamera();
        bool IsViewWireframe();

        // selects which set of per view render targets GetRenderTarget resolves to
        void SetViewRenderTargets(bool secondary);
        // (re)creates the secondary set at the active resolution when it is missing or stale, true when it did
        bool EnsureSecondaryRenderTargets();
        void ReleaseSecondaryRenderTargets();
        bool HasSecondaryRenderTargets();
        // points the per frame buffer slots at a frame resource
        void BindFrameResource(uint32_t index);
        // renders the secondary view with its own targets, history and frame slots, ahead of the primary in the same frame
        void RenderSecondaryView(Entity* camera_entity, Entity* root, uint32_t width, uint32_t height);
        // the lights the active view shades with
        const std::vector<Entity*>& GetViewLightEntities();

        // immutable per-frame scene snapshot prepared on the main thread and consumed by the dedicated render thread
        struct FramePacket
        {
            bool valid                          = false;
            bool can_render                     = false;
            bool render_world                   = false;
            bool scene_recorded                 = false;
            bool xr_should_render               = false;
            bool has_camera                     = false;
            bool camera_is_perspective          = true;
            bool has_directional_light          = false;
            bool has_lights                     = false;
            bool tlas_prepared_on_main          = false;
            bool particles_prepared             = false;
            bool icons_prepared                 = false;
            bool fonts_prepared                 = false;

            // camera snapshot
            math::Vector3 camera_position       = math::Vector3::Zero;
            math::Vector3 camera_forward        = math::Vector3::Forward;
            math::Vector3 camera_right          = math::Vector3::Right;
            math::Vector3 camera_up             = math::Vector3::Up;
            float camera_aperture                   = 2.8f;
            float camera_focus_distance             = 0.0f;
            float camera_shutter_speed              = 1.0f / 60.0f;
            float camera_iso                        = 500.0f;
            bool  camera_auto_exposure_enabled      = false;
            float camera_auto_exposure_adaptation   = 1.0f;
            float camera_auto_exposure_compensation = 0.0f;
            Camera* camera_identity                 = nullptr;
            float camera_near                   = 0.1f;
            float camera_far                    = 1000.0f;
            float camera_fov_horizontal         = 1.0f;
            float camera_fov_vertical           = 1.0f;
            math::Matrix camera_view            = math::Matrix::Identity;
            math::Matrix camera_projection      = math::Matrix::Identity;
            math::Matrix camera_view_projection = math::Matrix::Identity;
            math::Frustum camera_frustum;
            bool sun_casts_shadows              = false;

            // sun / environment snapshot
            math::Vector3 sun_direction         = math::Vector3::Down;
            Color sun_color                     = Color::standard_white;
            float sun_intensity                 = 0.0f;
            float sun_intensity_radiometric     = 0.0f;
            math::Vector3 wind                  = math::Vector3::Zero;
            math::Vector2 cloud_seed_offset     = math::Vector2::Zero;

            // screen-space shadow directional light forwards (ordered by slice index)
            std::vector<math::Vector3> sss_directional_forwards;

            // photo mode's exposure, the upload is laid out like photo_motion in photo_motion.hlsl
            PhotoMotion::Mode photo_mode     = PhotoMotion::Mode::Live;
            float photo_shutter              = 0.0f;
            bool photo_touched               = false; // a control is being used, so the light or the car may be about to change
            uint32_t photo_body_count        = 0;
            uint32_t photo_id_count          = 0;
            uint64_t photo_glass_slots       = 0; // a bit per body slot whose glass is blurred with the body
            std::vector<uint32_t> photo_upload;

            // uploads submission handoff from PrepareFrame -> ProduceFrame
            RHI_SyncPrimitive* uploads_timeline = nullptr;
            uint64_t           uploads_value    = 0;
            RHI_CommandList*   frame_lists[3]   = {};
            RHI_Frame_List     frame_bound      = RHI_Frame_List::Graphics;

            // render-thread owned debug/overlay buffers swapped from main thread vectors at PrepareFrame
            struct OutlineDraw
            {
                math::Matrix world        = math::Matrix::Identity;
                RHI_Buffer* vertex_buffer = nullptr;
                RHI_Buffer* index_buffer  = nullptr;
                uint32_t index_count      = 0;
                uint32_t index_offset     = 0;
                uint32_t vertex_offset    = 0;
            };
            std::vector<RHI_Vertex_PosCol> rt_lines_vertices;
            std::vector<RHI_Vertex_PosCol> rt_debug_triangles_vertices;
            std::vector<std::tuple<RHI_Texture*, math::Vector3>> rt_icons;
            std::vector<OutlineDraw> rt_outline_draws;
            Color rt_outline_color = Color::standard_renderer_lines;
        };

        void PrepareParticles();
        void PrepareIcons();
        void PrepareFonts();
        void PrepareFramePacket(bool can_render, bool render_world, bool xr_should_render);

        struct State
        {
            State()
            {
                m_cull_tasks.reserve(renderer_max_cull_tasks);
            }

            std::array<Renderer_DrawCall, renderer_max_draw_calls> m_draw_calls;
            uint32_t m_draw_call_count;
            std::array<Renderer_DrawCall, renderer_max_draw_calls> m_draw_calls_prepass;
            uint32_t m_draw_calls_prepass_count;
            std::array<Sb_DrawData, renderer_max_indirect_draws> m_indirect_draw_data;
            std::array<Render*, renderer_max_indirect_draws>     m_indirect_renders;
            uint32_t m_indirect_draw_count;
            uint32_t m_indirect_render_count;
            bool m_has_alpha_indirect    = false;
            bool m_has_impostor_indirect = false;
            std::vector<Sb_CullTask> m_cull_tasks;
            uint32_t m_cull_task_count;
            std::vector<uint32_t> m_tessellated_draws; // indices into m_draw_calls, args slot is the position in this list
            bool m_tessellated_gpu_culled = false;
            std::array<FrameResource, renderer_frame_resource_count> m_frame_resources;
            GeometryStats geometry_stats;
            double last_geometry_result_sec = 0.0;
            double next_geometry_sample_sec = 0.0;
            uint32_t meshlet_region_capacity = 1024 * 1024; // follows what the culls really emit, the worst case is over ten times that
            uint32_t m_frame_resource_index;
            uint32_t m_cpu_indirect_draw_arg_count;
            std::array<Sb_DrawData, renderer_max_draw_calls> m_draw_data_cpu;
            std::vector<DecalParameters> m_decal_data;
            std::unordered_map<const Render*, std::pair<uint32_t, uint32_t>> m_decal_ranges;
            uint32_t m_draw_data_count;
            bool m_draw_data_gpu_synced;
            std::array<RHI_Texture*, rhi_max_array_size> m_bindless_textures;
            std::vector<std::shared_ptr<RHI_Texture>> bindless_texture_owners;
            std::array<Sb_Light, rhi_max_array_size> m_bindless_lights;
            std::array<Sb_Aabb, renderer_max_aabbs> m_bindless_aabbs;
            bool m_bindless_samplers_dirty = true;
            PassState m_pass_state;
            Pcb_Pass m_pcb_pass_cpu;

            std::vector<RHI_Vertex_PosCol> m_lines_vertices;
            std::vector<RHI_Vertex_PosCol> m_debug_triangles_vertices;
            std::vector<PersistentLine> m_persistent_lines;
            std::vector<RHI_Vertex_PosTex> m_icons_vertices;
            std::vector<std::tuple<RHI_Texture*, math::Vector3>> m_icons;
            uint32_t m_frame_cb_ring_slot;
            std::atomic<bool> m_initialized_resources;
            bool m_transparents_present;
            bool m_water_present;
            bool m_non_ocean_water_present;
            bool m_ocean_async_in_flight = false;
            std::vector<math::Vector4> m_water_visibility_boxes;
            bool m_forward_transparents_present;
            bool m_is_hiz_suppressed;
            bool m_taau_reset_history = true;
            CrossQueueSync m_cross_queue_sync;
            std::vector<ShadowSlice> m_shadow_slices;
            uint32_t m_count_active_lights;
            uint32_t m_count_shading_lights;
            uint32_t m_count_bounce_lights; // the shading lights near the camera, they come first
            uint32_t m_volumetric_light_count;
            std::unique_ptr<RHI_AccelerationStructure> m_tlas;
            DistantShadowState distant_shadows;
            math::Vector2                 m_resolution_render;
            math::Vector2                 m_resolution_output;
            RHI_Viewport                  m_viewport;
            bool m_present_in_renderer = true;
            bool clean_view = false;
            bool m_first_frame_completed = false;
            uint64_t                      m_frame_num;
            FramePacket                   m_frame_packet;

            ~State();
        };
        State& state();
        inline auto& m_draw_calls = state().m_draw_calls;
        inline auto& m_draw_call_count = state().m_draw_call_count;
        inline auto& m_draw_calls_prepass = state().m_draw_calls_prepass;
        inline auto& m_draw_calls_prepass_count = state().m_draw_calls_prepass_count;
        inline auto& m_indirect_draw_data = state().m_indirect_draw_data;
        inline auto& m_indirect_renders = state().m_indirect_renders;
        inline auto& m_indirect_draw_count = state().m_indirect_draw_count;
        inline auto& m_indirect_render_count = state().m_indirect_render_count;
        inline auto& m_has_alpha_indirect = state().m_has_alpha_indirect;
        inline auto& m_has_impostor_indirect = state().m_has_impostor_indirect;
        inline auto& m_cull_tasks = state().m_cull_tasks;
        inline auto& m_cull_task_count = state().m_cull_task_count;
        inline auto& m_tessellated_draws = state().m_tessellated_draws;
        inline auto& m_tessellated_gpu_culled = state().m_tessellated_gpu_culled;
        inline auto& m_frame_resources = state().m_frame_resources;
        inline auto& m_frame_resource_index = state().m_frame_resource_index;
        inline auto& m_cpu_indirect_draw_arg_count = state().m_cpu_indirect_draw_arg_count;
        inline auto& m_draw_data_cpu = state().m_draw_data_cpu;
        inline auto& m_decal_data = state().m_decal_data;
        inline auto& m_decal_ranges = state().m_decal_ranges;
        inline auto& m_draw_data_count = state().m_draw_data_count;
        inline auto& m_draw_data_gpu_synced = state().m_draw_data_gpu_synced;
        inline auto& m_bindless_textures = state().m_bindless_textures;
        inline auto& m_bindless_lights = state().m_bindless_lights;
        inline auto& m_bindless_aabbs = state().m_bindless_aabbs;
        inline auto& m_bindless_samplers_dirty = state().m_bindless_samplers_dirty;
        inline auto& m_pass_state = state().m_pass_state;
        inline auto& m_pcb_pass_cpu = state().m_pcb_pass_cpu;

        inline auto& m_lines_vertices = state().m_lines_vertices;
        inline auto& m_debug_triangles_vertices = state().m_debug_triangles_vertices;
        inline auto& m_persistent_lines = state().m_persistent_lines;
        inline auto& m_icons_vertices = state().m_icons_vertices;
        inline auto& m_icons = state().m_icons;
        inline auto& m_frame_cb_ring_slot = state().m_frame_cb_ring_slot;
        inline auto& m_initialized_resources = state().m_initialized_resources;
        inline auto& m_transparents_present = state().m_transparents_present;
        inline auto& m_water_present = state().m_water_present;
        inline auto& m_non_ocean_water_present = state().m_non_ocean_water_present;
        inline auto& m_ocean_async_in_flight = state().m_ocean_async_in_flight;
        inline auto& m_water_visibility_boxes = state().m_water_visibility_boxes;
        inline auto& m_forward_transparents_present = state().m_forward_transparents_present;
        inline auto& m_is_hiz_suppressed = state().m_is_hiz_suppressed;
        inline auto& m_taau_reset_history = state().m_taau_reset_history;
        inline auto& m_cross_queue_sync = state().m_cross_queue_sync;
        inline auto& m_shadow_slices = state().m_shadow_slices;
        inline auto& m_count_active_lights = state().m_count_active_lights;
        inline auto& m_count_shading_lights = state().m_count_shading_lights;
        inline auto& m_count_bounce_lights = state().m_count_bounce_lights;
        inline auto& m_volumetric_light_count = state().m_volumetric_light_count;
        inline auto& m_tlas = state().m_tlas;
        inline auto& m_resolution_render = state().m_resolution_render;
        inline auto& m_resolution_output = state().m_resolution_output;
        inline auto& m_viewport = state().m_viewport;
        inline auto& m_present_in_renderer = state().m_present_in_renderer;
        inline auto& m_first_frame_completed = state().m_first_frame_completed;
        inline auto& m_frame_num = state().m_frame_num;
        inline auto& m_frame_packet = state().m_frame_packet;

        // Sky misses and diffuse SH must agree about cloud cover. The background
        // keeps the full resolution clear panorama, with clouds composited later.
        inline RHI_Texture* GetLightingEnvironment()
        {
            const bool cloudy = m_pass_state.cloud_environment.environment_ready && view().frame.cloud_coverage > 0.0f;
            return GetRenderTarget(cloudy ? Renderer_RenderTarget::cloud_environment : Renderer_RenderTarget::skysphere);
        }
    }
}

#include "passes/render_pass.h"
