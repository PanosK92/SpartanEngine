/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/bounding_box.h"
#include "../memory/gpu_memory.h"
#include "environment/environment.h"
#include <span>
#include <string>
#include <vector>
#include <cstdint>
#include <functional>
#include <memory>

namespace pugi { class xml_node; }

namespace spartan
{
    class Entity;
    enum class ComponentType : uint32_t;
    class ProgressTask;
    class Camera;
    class Light;
    class Render;
    struct RenderSceneData;
    struct WorldWorkCounters;
    struct PlayState;

    // Installed by the application. The scene owns entities; the application owns game policy.
    struct WorldCallbacks
    {
        void (*before_load)() = nullptr;
        bool (*prepare)(const std::vector<Entity*>&, const ProgressTask&) = nullptr;
        void (*before_entities_destroyed)() = nullptr;
        void (*after_entities_destroyed)() = nullptr;
        void (*stop_play)() = nullptr;
        void (*before_tick)(float) = nullptr;
        void (*after_tick)(float) = nullptr;
        void (*after_pretick)() = nullptr;
        void (*controls)() = nullptr;
        void (*save)(pugi::xml_node&) = nullptr;
        void (*load)(pugi::xml_node&) = nullptr;
    };

    // metadata structure for reading world info without fully loading
    struct WorldMetadata
    {
        std::string file_path;
        std::string name;
        std::string description;
        GpuMemoryBudget vram_budget;
    };

    // owns every entity, its serialization and the cached per-component entity lists the renderer reads
    class World
    {
    public:
        // Worker construction is private until the outer batch completes.
        class EntityBatch
        {
        public:
            EntityBatch();
            ~EntityBatch();
            void Commit();
            EntityBatch(const EntityBatch&) = delete;
            EntityBatch& operator=(const EntityBatch&) = delete;
        private:
            friend class World;
            EntityBatch* previous;
            std::vector<Entity*> entities;
        };

        static void SetCallbacks(const WorldCallbacks& callbacks);

        // system
        static void Initialize();
        static void Shutdown();
        static void Tick();
        static const WorldWorkCounters& GetWorkCounters();
        static uint64_t GetWorkCounterTick();

        // io
        static bool SaveToFile(std::string file_path);
        static bool SaveToFileAsync(std::string file_path);
        static bool LoadFromFile(const std::string& file_path);
        // clears to an empty world at the start of the next frame, with the same teardown a load does
        static bool New();
        static bool IsLoadingFromFile();
        static bool IsPreparing();
        static bool IsWarmingUp();
        static void ProcessPendingLoad();
        static bool IsSaving();
        // Empty until a world has a file path; generated caches must not spill into the project root.
        static std::string GetResourceDirectory();
        static std::string GetResourceDirectory(const std::string& world_file_path);
        // Where new meshes, materials and textures go: the project's library/ when it keeps one, else the resource directory.
        static std::string GetContentDirectory();
        // Prefer the active world's resource, then its library, then the shared path relative to the project directory.
        static std::string ResolveResourcePath(const std::string& world_path, const std::string& shared_path);
        // mcp ai blockout output, world save leaves these alone
        static void SetGeneratedResourceDirectory(const std::string& directory);
        static const std::string& GetGeneratedResourceDirectory();
        // curated asset library, separate from raw mcp blockout output
        static void SetLibraryResourceDirectory(const std::string& directory);
        static const std::string& GetLibraryResourceDirectory();
        static std::vector<std::string> GetLastResourceCleanup();
        static std::vector<std::string> GetLastResourceCleanupFailures();

        // entities
        static Entity* CreateEntity();
        static Entity* CreateTransientEmitter(Entity* parent, const char* name);
        static Entity* CreateTerrainDetail(Entity* terrain, const std::string& name);
        static void AttachTerrainCollision(Entity* child);

        // drain freshly created entities into the live lists, a caller that must render what it just
        // built in the same frame has to do this because the renderer only reads the live lists
        static void ProcessPendingAdditions();

        // lua is single threaded, so script init is queued during a bulk load and run in order once every entity exists
        static bool IsDeferringScriptInit();
        static void AddDeferredScriptInit(int order, std::function<void()>&& init);

        static bool EntityExists(Entity* entity);
        static void RemoveEntity(Entity* entity);
        static bool CancelPendingRemoval(Entity* entity);
        static void RemoveEntityImmediate(Entity* entity);
        static void GetRootEntities(std::vector<Entity*>& entities);
        static void MoveEntityToIndex(Entity* entity, uint32_t index);
        static void MoveRootEntityNear(Entity* entity_to_move, Entity* target_entity, bool insert_after);
        static Entity* GetEntityById(uint64_t id);
        // Same lookup order and lifetime as GetEntityById, with nullptr for each missing ID.
        static void GetEntitiesById(std::span<const uint64_t> ids, std::vector<Entity*>& result);
        static const std::vector<Entity*>& GetEntities();
        // Owner thread only. Consume the borrowed result before the next query or world edit.
        static const std::vector<Entity*>& GetEntitiesWithTag(const std::string& tag, bool prefix = false);
        static void NotifyTagChanged(const std::string& tag);
        static uint64_t GetTreeTagRevision();
        // Moves when authored content is published, removed, retagged or repathed. Streamed
        // transient entities never move it, so a whole world scan can wait for a real edit.
        static uint64_t GetAuthoredRevision();
        static void NotifyAuthoredChanged();
        // While it lives, what this thread creates is no edit of the world. For actors that come and go in the editor too.
        class RuntimeScope
        {
        public:
            RuntimeScope();
            ~RuntimeScope();
            RuntimeScope(const RuntimeScope&) = delete;
            RuntimeScope& operator=(const RuntimeScope&) = delete;
        };
        static const std::vector<Entity*>& GetTerrainCandidates();
        static const std::vector<Entity*>& GetAmbientCandidates();
        static const std::vector<Entity*>& GetEntitiesLights();
        static const std::vector<Entity*>& GetEntitiesWithRender();
        static const std::vector<const RenderSceneData*>& GetRenderSceneData();
        static void InvalidateRenderSceneData(Entity* entity = nullptr);
        // component membership changed, so the light, render, logic and pre tick lists must be rebuilt
        static void InvalidateEntityViews();
        static void InvalidateEntityViews(Entity* entity, ComponentType type);
        // non-render component state changed; resolve entity views without forcing a full render spatial index rebuild
        static void InvalidateNonRenderEntityViews(Entity* entity = nullptr);
        static void InvalidatePhysicsViews(Entity* entity, bool streaming_only = false);
        static void NotifyCollisionChanged(Entity* entity);
        static void NotifyRenderBoundsChanged(Render* render);
        // editor gizmo icons, excludes render-only props
        static const std::vector<Entity*>& GetEntitiesWithIcon();
        static const std::vector<Entity*>& GetEntitiesWithParticles();
        static const std::vector<Entity*>& GetEntitiesWithVolume();
        static const std::vector<Entity*>& GetRaceDriverCandidates();

        // true while play mode is still spreading Entity::Start across frames
        static bool IsPlayBooting();

        // misc
        static const std::string& GetName();
        static const std::string& GetDisplayName();
        static const std::string& GetFilePath();
        static void SetFilePath(const std::string& path);
        static math::BoundingBox& GetBoundingBox();
        static Camera* GetCamera();
        static Camera* GetGameplayCamera(); // unaffected by a sequencer camera override
        static void SetActiveCamera(Entity* entity, float focus_distance = 0.0f, float exposure_bias = 0.0f);
        static float GetCameraFocusDistance();
        static float GetCameraExposureBias();
        static Entity* GetActiveCameraOverride();
        static Light* GetDirectionalLight();
        static float GetDaylightIlluminance(); // lux the sun puts on level ground after clouds, what decides if lamps are needed
        static uint32_t GetLightCount();
        static uint32_t GetAudioSourceCount();

        // world time: 0.0 = midnight, 0.5 = noon, 1.0 = next midnight
        static float GetTimeOfDay(bool use_real_world_time = false);
        static void SetTimeOfDay(float time_of_day);

        static EnvironmentState GetEnvironment();

        // wind
        static const math::Vector3& GetWind();
        static math::Vector3 SampleWind(const math::Vector3& position, float time);
        static void SetWind(const math::Vector3& wind);

        // puddliness: 0 = dry ground, 1 = standing water in every low spot of terrain and roads
        static float GetPuddliness();
        static void SetPuddliness(float puddliness);

        // clouds, horizontal noise offset in meters, rerolled on every world load
        static const math::Vector2& GetCloudSeedOffset();

        // world metadata
        static const std::string& GetDescription();
        static void SetDescription(const std::string& description);

        // read metadata from a world file without fully loading it
        static bool ReadMetadata(const std::string& world_file_path, WorldMetadata& metadata);

    private:
        friend class PlaySession;
        static void ClearScene();
        static void RestorePlayState(const std::shared_ptr<PlayState>& state);
        // Async saves serialize on the caller and dispatch only the XML write.
        static bool SaveToFileInternal(std::string file_path, bool asynchronous);
        static void ProcessPendingRemovals();
    };
}
