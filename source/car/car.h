/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===========================
#include <vector>
#include <memory>
#include "../math/vector2.h"
#include "../math/vector3.h"
#include "../math/bounding_box.h"
#include "../rendering/materials/material.h"
#include "../world/components/physics.h"
#include "car_physics_types.h"
#include "car_engine_sound_synthesis.h"
#include "drive_audio.h"
#include "car_chase_camera.h"
//======================================

namespace pugi
{
    class xml_node;
}

namespace car
{
    struct car_definition;
}

namespace spartan
{
    class Entity;
    class Mesh;
    class Physics;
    class CarSurfaceEffects;
    class AiDriver;
    class CarPhysicsMeshView;

    // view modes for car camera, in the order v cycles through them
    enum class CarView
    {
        Chase,
        Hood,
        Interior, // the driver's eye from the .car cockpit, the head turns with right click drag or the right stick
        Wheel
    };

    enum class CarVisualizationPreset
    {
        Full,
        Skeleton,
        PhysicsMeshes
    };

    // headlight beam, the values match the mode numbers car_lights.lua reads
    enum class CarHeadlights : uint8_t
    {
        Off,
        Low,
        High
    };

    // self-contained drivable car class
    // handles entity hierarchy creation, physics setup, input, camera, sounds, and telemetry
    class Car
    {
    public:
        // configuration for car creation
        struct Config
        {
            math::Vector3 position       = math::Vector3::Zero;
            std::string   car_file;                // .car definition file, the single source of truth for the car
            bool          drivable       = false;  // creates vehicle physics with wheels
            bool          static_physics = false;  // kinematic physics on the body (for display)
            bool          show_telemetry = false;  // shows vehicle telemetry hud
            bool          camera_follows = false;  // attach camera to follow the car
            bool          dyno = false; // secured hub dynamometer, controlled by its own panel
            bool          customize_materials = true;
            MaterialPaintPreset paint_preset = MaterialPaintPreset::Metallic;
            Color               paint_color  = Color(100.0f / 255.0f, 0.0f, 0.0f, 1.0f);
            std::string         paint_name;              // a car_paints palette name, overrides paint_preset and paint_color
            std::string         paint_finish;            // a car_paints finish name laid over the colour, e.g. carbon
            bool                paint_picker = false;    // shows the showroom panel during play
            VehicleSimMode      vehicle_sim_mode = VehicleSimMode::Full;
        };

        static std::string GetDefaultFile();

        // factory method - creates a car and adds it to the registry
        static Car* Create(const Config& config);
        static void HideModelTemplate(Mesh* mesh); // for whoever loads a car model ahead of the car

        // create car from prefab xml node (for world loading)
        static Entity* CreatePrefab(pugi::xml_node& node, Entity* parent);

        // registers the built in prefabs owned by the car module
        static void RegisterPrefabs();

        // global lifecycle (tick happens automatically through entity system)
        static void ShutdownAll();
        static std::vector<Car*> GetAll();
        // the drivable car the player owns, the one under a CarReset entity, otherwise the first drivable one
        static Car* GetPlayerCar();

        // instance lifecycle
        void Destroy();
        
        // called automatically by the Physics component through the entity tick system
        void Tick();

        // entity access
        Entity* GetRootEntity() const  { return m_vehicle_entity ? m_vehicle_entity : m_body_entity; }
        Entity* GetBodyEntity() const  { return m_body_entity; }
        const CarSurfaceEffects* GetSurfaceEffects() const { return m_surface_effects.get(); }
        const car::car_definition* GetDefinition() const { return m_definition; }

        // vehicle interaction
        void Enter();
        void Exit(bool position_player = true);
        // gets out and stands the player with their eyes at eye_position, looking along look_direction, for a script that animated the way out
        void ExitTo(const math::Vector3& eye_position, const math::Vector3& look_direction);

        // a car script can own getting in and out, e then only raises a request the script answers, so it can check the door and animate the way
        void SetEntryScripted(bool scripted);
        bool IsEntryScripted() const { return m_entry_scripted; }
        bool ConsumeEnterRequest();
        bool ConsumeExitRequest();
        // while a script holds the camera it hangs off the body where the script puts it, the car leaves it alone and holds the pedals
        void SetCameraScripted(bool scripted);
        bool IsCameraScripted() const { return m_camera_scripted; }
        // where the car wants a part of its driver (seat, wheel, hand_left, foot_right, ...), an entity on the body or on the
        // part it rides, declared in the .car <driver> element. null when the car does not declare that anchor
        Entity* GetDriverAnchor(const std::string& name) const;
        // the driver's right hand leaves the wheel for the "driver_reach" entity a script put on the body, whose forward runs
        // along the hand and up out of its back. pose is a HandPose. it has to be asked for every tick and lapses on its own
        void SetDriverReach(uint8_t pose) { m_reach_pose = pose; m_reach_hold = 0.1f; }
        uint8_t GetDriverReachPose() const { return m_reach_pose; }
        float ConsumeDriverReach(float dt) { const float hold = m_reach_hold; m_reach_hold = std::max(0.0f, hold - dt); return hold; }
        // how far the hand got, 1 is touching. stays at 0 while the wheel or the gears need it
        void SetDriverReachBlend(float blend) { m_reach_blend = blend; }
        float GetDriverReachBlend() const { return m_reach_blend; }
        CarView GetView() const { return m_current_view; }
        bool IsOccupied() const { return m_is_occupied; }
        bool IsDrivable() const { return m_is_drivable; }

        // spectating: camera, hud and sounds follow a car someone else drives, the player has no control over it
        void Spectate();
        void StopSpectating();
        bool IsSpectated() const { return s_spectated == this; }
        // the car the camera, hud and sounds belong to, driven or spectated
        bool IsViewed() const { return m_is_occupied || IsSpectated(); }
        static Car* GetViewed();
        // model name plus the entity it lives on, so identical models can be told apart
        std::string GetDisplayName() const;
        // true when the player controller is close enough to get in
        bool IsPlayerInRange() const;

        // controls (only effective when occupied)
        void SetThrottle(float value);
        void SetBrake(float value);
        void SetSteering(float value);
        void SetHandbrake(float value);
        void ResetToSpawn();
        bool CanRecover() const;
        void Recover();
        void PrepareForPlayStop();
        void SummonToPlayer();
        static void SummonPlayerCar();

        // when true, external control owns vehicle input and interaction
        void SetExternallyControlled(bool controlled) { m_externally_controlled = controlled; }
        bool IsExternallyControlled() const { return m_externally_controlled; }
        // bounding box of all render components in the hierarchy
        math::BoundingBox GetCarAABB() const;

        // an ai driver takes the wheel of this car, the player's included, nullptr hands the controls back
        // the car owns and ticks the driver during play, stopping play releases it
        void SetAiDriver(std::unique_ptr<AiDriver> driver);
        AiDriver* GetAiDriver() const { return m_ai_driver.get(); }

        // a timeline drives the car for a shot, the driver overlays and controls cheat sheet stay hidden
        void SetCinematic(bool cinematic) { m_cinematic = cinematic; }
        bool IsCinematic() const { return m_cinematic; }

        // wheelbase in meters, full lock road wheel angle in radians and the steering input exponent, for drivers that steer by geometry
        bool GetSteeringGeometry(float& wheelbase, float& max_steer_angle, float& linearity) const;

        // teleports the car to rest with its wheels on the given road surface point, used to stage a take
        void PlaceAt(const math::Vector3& ground_position, const math::Quaternion& rotation);
        // Restore an already measured body pose without applying ride height twice.
        void PlaceRootAt(const math::Vector3& position, const math::Quaternion& rotation);
        // how far the root entity sits above the ground the wheels rest on, along the car's up axis
        float GetRootHeight() const;

        // view control
        static bool IsCameraControlled(Entity* camera);
        void CycleView();
        void SetView(CarView view);
        CarView GetCurrentView() const { return m_current_view; }

        // telemetry
        void SetShowTelemetry(bool show) { m_show_telemetry = show; }
        bool GetShowTelemetry() const { return m_show_telemetry; }
        void SetVisualizationPreset(CarVisualizationPreset preset);
        CarVisualizationPreset GetVisualizationPreset() const { return m_visualization_preset; }
        // physics views: toggle chassis collision hull overlay, painted mesh stays hidden
        void SetSkeletonShowCollision(bool show);
        bool GetSkeletonShowCollision() const { return m_skeleton_show_collision; }
        void SetVehicleSimMode(VehicleSimMode mode);
        VehicleSimMode GetVehicleSimMode() const;
        void LoadDefinition(const car::car_definition* definition);
        void SetModelPickerEnabled(bool enabled) { m_model_picker_enabled = enabled; }
        bool GetModelPickerEnabled() const { return m_model_picker_enabled; }

        void SetCameraShake(bool enabled) { m_camera_shake = enabled; }
        bool GetCameraShake() const { return m_camera_shake; }
        void SetCameraSpeedEffects(bool enabled) { m_camera_speed_effects = enabled; }
        bool GetCameraSpeedEffects() const { return m_camera_speed_effects; }

        // exterior lamps, applied to the headlight and brake light children by the car's light script
        // switching the headlights on or off takes the rear position lamps with them, the rear lamps can then be set on their own
        // the emissive lens materials follow the switches too, once something has switched them
        void SetHeadlights(CarHeadlights mode);
        CarHeadlights GetHeadlights() const { return m_headlights; }
        void CycleHeadlights();
        void SetRearLamps(bool on);
        // the pedal lets go of the stop lamps while the game is paused, a photo can press it
        void SetStopLamp(bool on) { m_stop_target = on ? 1.0f : 0.0f; }
        bool GetRearLamps() const { return m_rear_lamps; }
        // how lit each lamp is right now, 0 dark to 1 lit, they ease towards their switch the way a real lamp warms up and cools down
        // the stop lamps follow the brake pedal and flash while the abs works a hard stop
        float GetHeadlightLevel() const { return m_headlight_level; }
        float GetRearLampLevel() const { return m_rear_lamp_level; }
        float GetStopLamp() const { return m_stop_lamp; }
        // Spline cars animate their lights without ticking a sleeping chassis.
        void TickLamps(float delta_time, float brake, bool abs_active = false);
        void TickTrafficBody(float delta_time, float acceleration, float speed, float curvature, float camera_distance_squared);
        // Visual override for paused takes, leaves pedal input and lamp targets untouched.
        void SetReplayLamps(float headlights, float rear, float stop)
        {
            m_headlight_level = headlights;
            m_rear_lamp_level = rear;
            m_stop_lamp = stop;
            ApplyLamps();
        }
        // true when the car carries headlight entities to switch
        bool HasLights() const;
        // true when the car has lamps of any kind to switch, entities or emissive lenses
        bool HasSwitchableLamps() const;

        // steers the front wheels from outside the cockpit, a parked car holds the angle, -1 full left lock to 1 full right lock
        void SetSteeringRequest(float value);
        float GetSteeringRequest() const { return m_steering_request; }
        uint64_t GetSteeringWheelId() const { return m_steering_wheel_id; }

        // doors and lids the .car file declares as openings, 0 shut to 1 fully open, they swing there over a moment
        // name "all" addresses every opening, returns false when no opening has that name
        bool SetOpeningTarget(const std::string& name, float target);
        void ToggleOpenings();
        struct OpeningStatus
        {
            std::string name;
            float amount = 0.0f;
            float target = 0.0f;
        };
        std::vector<OpeningStatus> GetOpenings() const;

        // camera orbit (right stick control)
        void AddCameraOrbitYaw(float delta);
        void AddCameraOrbitPitch(float delta);

        // body paint, applied live to every painted panel, the index is into car_paints::palette, -1 is the world's own paint
        void SetPaint(int palette_index);
        int GetPaintIndex() const { return m_paint_index; }
        // the first painted material, read it to show the current finish
        Material* GetPaintMaterial() const;
        // a car_paints::finish laid over whichever colour is applied, 0 keeps the colour's own finish
        void SetPaintFinish(int finish_index);
        int GetPaintFinish() const { return m_paint_finish; }
        // fine tunes the finish on every painted panel until the next SetPaint
        void SetPaintProperty(MaterialProperty property, float value);
        bool HasPaintPicker() const { return m_paint_picker; }
        // draws the showroom panel (paint, finish, turntable, lamps, steering) for the first showroom car during play
        // display cars have no tick of their own
        static void TickShowroomPanel();

    private:
        std::shared_ptr<CarSurfaceEffects> m_surface_effects;
        Car() = default;
        ~Car();

        // creation helpers
        Entity* CreateBody(std::vector<Entity*>* out_excluded_entities = nullptr);
        Entity* SpawnWheelBase();
        void CreateDrivableModel(Physics* physics, bool replacing);
        void CreateWheels(Physics* physics);
        void CreatePropWheels(Entity* root, const std::vector<Entity*>& baked_wheel_entities);
        void CreateAudioSources(Entity* parent_entity);

        // camera view helpers
        Entity* FindCameraEntity() const;
        void ConfigureCameraForView();
        void ConfigureWheelCamera(Entity* camera);
        void MountCamera(Entity* camera); // remembers where the camera was just placed, vibration moves it around that
        bool HasCockpit() const;

        // tick helpers
        void TickInput();
        void TickControllerFeedback(Physics* physics, float dt);
        void TickSounds();
        void TickCameraVibration();
        void TickChaseCamera();
        void TickMountedCamera();
        void TickEnterExit();
        void TickViewSwitch();
        void TickSummon();
        void TickVisualization();
        void ClearPhysicsMeshes();
        void TickCarPicker();
        void StopSounds();
        void ApplySkeletonBodyVisibility();
        void ApplyPaint(Material* material, RHI_Texture* original_color_texture) const;
        void ApplyPaintAll();
        void ApplyLamps();
        void SwitchLamps();
        // drives the incandescence of each brake rotor from its simulated temperature
        void TickBrakeGlow();
        // finds the opening and steering wheel parts in a freshly created body
        void BindBodyParts();
        void TickBodyParts();
        // restore=false when the cached entities are about to be destroyed
        void ClearBodyRenderStates(bool restore);

        // Chase camera input tuning
        static constexpr float orbit_bias_speed         = 1.5f;
        static constexpr float pitch_bias_max           = 1.5f;
        // mouse orbit (right_click drag) tuning, radians per pixel
        static constexpr float mouse_orbit_sensitivity_yaw   = 0.005f;
        static constexpr float mouse_orbit_sensitivity_pitch = 0.004f;
        // how far the driver can turn their head in the interior view, radians
        static constexpr float interior_look_yaw_max       = 2.4f;
        static constexpr float interior_look_pitch_up_max   = 0.8f;
        static constexpr float interior_look_pitch_down_max = 1.0f;
        // the eyes sit in front of the neck and swing around it, metres and radians. this keeps the open collar behind the view
        static constexpr float interior_neck_to_eye         = 0.11f;
        static constexpr float interior_look_down_lean      = 0.05f;
        static constexpr float interior_neck_yaw_max        = 1.7f; // further round is the headrest, only the eyes turn from here
        static constexpr float interior_look_pitch_back_max = 0.55f;

        // instance state
        const ::car::car_definition* m_definition = nullptr; // loaded from the .car file
        Entity*           m_vehicle_entity  = nullptr;  // root entity for drivable cars
        Entity*           m_body_entity     = nullptr;  // car body mesh entity
        Entity*           m_window_entity   = nullptr;  // car window entity (for hiding when inside)
        uint8_t           m_reach_pose      = 0;
        float             m_reach_hold      = 0.0f;
        float             m_reach_blend     = 0.0f;
        bool              m_is_occupied     = false;
        bool              m_dyno = false;
        bool              m_show_telemetry  = false;
        bool              m_is_drivable     = false;
        bool              m_camera_follows  = false;    // auto-enter car when play mode starts
        bool              m_was_playing     = false;    // tracks play mode state for auto-enter
        bool              m_externally_controlled  = false;    // external control owns vehicle input and interaction
        bool              m_pad_steering           = false;    // keep stick control through a countersteer reversal
        float             m_wheel_at_pad_input     = 0.0f;
        bool              m_entry_scripted  = false;
        bool              m_enter_requested = false;
        bool              m_exit_requested  = false;
        bool              m_camera_scripted = false;
        std::unique_ptr<AiDriver> m_ai_driver;
        bool              m_cinematic       = false;
        CarView           m_current_view    = CarView::Chase;
        bool m_model_picker_enabled = true;
        CarVisualizationPreset m_visualization_preset = CarVisualizationPreset::Full;
        bool              m_skeleton_show_collision = false;
        std::shared_ptr<CarPhysicsMeshView> m_physics_mesh_view;
        MaterialPaintPreset m_paint_preset  = MaterialPaintPreset::Metallic;
        Color             m_paint_color     = Color(100.0f / 255.0f, 0.0f, 0.0f, 1.0f);
        bool              m_customize_materials = true;
        int               m_paint_index     = -1;
        bool              m_paint_picker    = false;
        int               m_paint_finish    = 0;
        std::vector<std::shared_ptr<Material>> m_paint_materials;
        std::vector<RHI_Texture*> m_paint_color_textures; // per paint material, what the carbon finish swaps out
        RHI_Texture*      m_carbon_weave    = nullptr;    // the car's own carbon trim weave, the carbon finish lays it on the body

        // emissive lamp lenses and the glow their preset gives them when lit
        struct LampMaterial
        {
            std::shared_ptr<Material> material;
            float emission = 0.0f;
            bool stop_only = false; // a high mounted stop lamp, dark unless braking
        };
        std::vector<LampMaterial> m_lamp_white;
        std::vector<LampMaterial> m_lamp_red;
        bool  m_lamps_switched    = false; // a display car's lenses glow as authored until something switches the lamps
        bool  m_lamps_ticked      = false; // a car nothing ticks has no time to fade over, its lamps switch at once
        float m_headlight_level   = 0.0f;  // 0 dark to 1 lit
        float m_high_beam_level   = 0.0f;
        float m_rear_lamp_level   = 0.0f;
        float m_stop_lamp         = 0.0f;
        float m_stop_target       = 0.0f;  // what the pedal and the abs ask of the stop lamps
        float m_stop_flash_hold   = 0.0f;  // seconds the stop lamps keep flashing after the abs last worked
        float m_stop_flash_phase  = 0.0f;
        float m_steering_request  = 0.0f;

        struct TrafficBody
        {
            math::Quaternion rest;
            math::Vector2 angle, rate, applied; // pitch and roll in vehicle space
            bool active = false;
        } m_traffic_body;

        // every wheel owns its rotor material so each one glows with its own brake temperature
        std::shared_ptr<Material> m_brake_rotors[4];
        float m_brake_glow_nits[4] = {}; // last luminance applied to each rotor

        struct OpeningState
        {
            uint64_t         entity_id = 0; // id not raw pointer, the body can be rebuilt between ticks
            std::string      name;
            math::Quaternion shut_rotation;
            math::Vector3    axis;
            float            angle  = 0.0f; // radians at fully open
            float            amount = 0.0f;
            float            target = 0.0f;
        };
        std::vector<OpeningState> m_openings;
        uint64_t         m_steering_wheel_id = 0;
        math::Quaternion m_steering_wheel_rest;
        bool              m_spawn_error_logged = false;
        car_camera::ChaseState m_chase_camera;
        car_camera::CabinVibration m_camera_vibration;
        float m_camera_road = 0.0f; // roughness under the tires, 0 smooth to 1 loose
        math::Vector3 m_camera_mount_position; // where the hood, cabin and wheel cameras sit at rest, local to their parent
        math::Quaternion m_camera_mount_rotation;
        bool m_camera_shake = true;
        bool m_camera_speed_effects = true;
        CarHeadlights m_headlights = CarHeadlights::Off;
        bool m_rear_lamps          = false;

        struct BodyRenderState
        {
            // id not raw pointer, play stop can destroy the entity between ticks
            uint64_t entity_id = 0;
            bool active        = false;
        };
        std::vector<BodyRenderState> m_body_render_states;

        // mouse orbit state (right_click drag)
        bool              m_orbit_mouse_active        = false;
        math::Vector2     m_orbit_mouse_last_position = math::Vector2(0.0f, 0.0f);

        // interior view head turn relative to looking straight ahead, positive yaw is right, positive pitch is down
        float m_interior_look_yaw   = 0.0f;
        float m_interior_look_pitch = 0.0f;

        // sound state
        engine_sound::engine_config m_engine_sound_config;
        friend drive_audio::Frame drive_audio::Capture(Car*);
        friend void drive_audio::Apply(Car*, const drive_audio::Frame&, bool, bool);
        friend void drive_audio::Restore(Car*);
        drive_audio::Frame m_sound_frame;
        enum class SoundPreview { Off, Paused, Playing };
        SoundPreview m_sound_preview = SoundPreview::Off;
        bool m_engine_sound_configured = false;
        bool m_engine_sound_cranking = false;

        // haptic feedback state
        float m_haptic_left  = 0.0f;
        float m_haptic_right = 0.0f;
        float m_haptic_shift = 0.0f;
        float m_haptic_phase = 0.0f;
        float m_haptic_compression[4] = {};
        int m_haptic_gear = 0;
        bool m_haptic_initialized = false;
        bool m_controller_feedback_enabled = true;

        // static registry of all cars
        static std::vector<Car*> s_cars;
        static Car* s_spectated;
        static bool s_car_picker_on_foot; // f3 on foot shows the car list alone
        static bool s_paint_picker_hidden; // p hides the showroom panel
    };
}
