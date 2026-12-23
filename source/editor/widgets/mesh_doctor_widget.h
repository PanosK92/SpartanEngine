/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========================
#include "widget.h"
#include "../mesh_doctor/mesh_doctor.h"
#include "math/vector2.h"
#include "math/vector3.h"
#include "rhi/vertex.h"
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
//===================================

namespace spartan
{
    class Entity;
    class Material;
    class Mesh;
    class RHI_Texture;
    enum class Renderer_SecondaryViewBackdrop;
}

// finds the meshes that carry more triangles than their size needs, shows what a lighter one looks like next to the
// original, and swaps it in. the work itself lives in mesh_doctor/, this is the window and the control surface for it
class MeshDoctor : public Widget
{
public:
    enum class Show
    {
        Compare,
        Original,
        Light
    };

    enum class Look
    {
        Clay,
        Wireframe,
        Moved,
        Checker
    };

    enum class Task
    {
        None,
        Counting,
        Checking,
        Textures,
        Optimizing,
        Restoring
    };

    struct Status
    {
        std::string loaded_path;
        std::string asset_id;    // when the world's catalog knows this file
        std::string message;
        std::string last_error;
        uint64_t previewed_entity   = 0;
        uint64_t vertices           = 0; // of what the preview shows, the original of a mesh
        uint64_t triangles          = 0;
        uint64_t light_vertices     = 0;
        uint64_t light_triangles    = 0;
        float moved_max             = 0.0f; // metres
        float bend_degrees          = 0.0f;
        float tolerance             = 0.0f; // metres
        float strength              = 1.0f;
        bool opening                = false;
        bool treating               = false;
        Task task                   = Task::None;
        uint32_t done               = 0;
        uint32_t total              = 0;
        bool scanned                = false;
        bool checked                = false;
        float yaw = 0.0f, pitch = 0.0f, zoom = 1.0f;
        Show show = Show::Compare;
        Look look = Look::Clay;
    };

    explicit MeshDoctor(Editor* editor);
    ~MeshDoctor() override;

    void OnTick() override;
    void OnVisible() override;
    void OnInvisible() override;
    void OnTickVisible() override;
    void WaitForJobs();

    // control surface, everything the window can do can be driven from outside it
    void SetPanelVisible(bool visible);
    Status GetStatus() const;
    bool Scan(std::string& error);
    bool ScanTextures(std::string& error);
    void Stop();
    // a mesh or model opens with its light version next to it, a prefab or material is shown as it is
    // an asset id or name from the world's catalog works as well as a path
    bool Open(const std::string& query, std::string& error);
    bool OpenEntity(uint64_t id, std::string& error);
    void SetView(std::optional<float> yaw, std::optional<float> pitch, std::optional<float> zoom, std::optional<float> focus_x = std::nullopt, std::optional<float> focus_y = std::nullopt);
    void SetDisplay(std::optional<Show> show, std::optional<Look> look);
    void SetStrength(float strength);
    bool Capture(const std::string& path, uint32_t width, uint32_t height, spartan::Renderer_SecondaryViewBackdrop backdrop, std::string& error);
    bool Apply(const std::vector<std::string>& paths, std::string& error);
    bool Restore(const std::vector<std::string>& paths, std::string& error);
    const std::vector<mesh_doctor::Entry>& GetEntries() const          { return m_entries; }
    const std::vector<mesh_doctor::TextureEntry>& GetTextures() const  { return m_textures; }
    bool HasScannedTextures() const                                    { return m_textures_scanned; }

    static const char* task_name(Task task);
    static const char* show_name(Show show);
    static const char* look_name(Look look);

private:
    // one mesh ready to draw, all parts together and scaled so its bounding sphere has a radius of one
    struct Shape
    {
        std::vector<spartan::RHI_Vertex_PosTexNorTan> vertices;
        std::vector<uint32_t> indices;
        std::vector<float> moved; // per vertex, metres
    };

    struct Opened
    {
        mesh_doctor::Model model;
        Shape shape;
        spartan::math::Vector3 center  = spartan::math::Vector3::Zero;
        spartan::math::Vector3 extents = spartan::math::Vector3::One; // after scaling
        float radius                   = 1.0f;
        float size                     = 0.0f;
        // small things far apart, like the lamps of a runway, would all be thinner than a pixel, so one spot is shown
        spartan::math::Vector3 spot    = spartan::math::Vector3::Zero;
        float spot_reach               = 0.0f; // metres to every side, zero when the whole file is on show
        std::string error;
    };

    struct Treated
    {
        mesh_doctor::Treatment treatment;
        Shape shape;
    };

    struct Written
    {
        std::vector<mesh_doctor::Entry> entries;
        std::vector<std::string> errors;
        uint64_t triangles_before = 0;
        uint64_t triangles_after  = 0;
        bool restored             = false;
    };

    static Shape build_shape(const Opened& opened, const mesh_doctor::Treatment* treatment);
    static void find_spot(Opened& opened);
    static void keep_spot(const Opened& opened, Shape& shape);
    static std::shared_ptr<Opened> open_file(const std::string& path);

    // jobs
    bool IsWorking() const;
    const char* Blocker() const;
    void StartOpen(const std::string& path);
    void StartTreat();
    bool StartWrite(const std::vector<std::string>& paths, bool restore, std::string& error);
    void FinishOpen();
    void FinishWrite(Written written);
    void CountUses();
    void UpdateRows();
    mesh_doctor::Entry* FindEntry(const std::string& path);

    // preview
    void DestroyScene();
    void BuildScene();
    void RefreshGeometry();
    void ApplyLook();
    void PlaceParts();
    void UpdateCamera();
    bool RequestRender(uint32_t width, uint32_t height);
    bool ShowsBoth() const;
    void ResetView();
    void OnWorldUnloading();

    // window
    void DrawToolbar();
    void DrawSummary();
    void DrawMeshes(float width, float height);
    void DrawTextures(float width, float height);
    void DrawPreview(float width, float height);
    void DrawImage(float width, float height);
    void DrawInspector(float width, float height);
    void DrawTextureInspector(float width, float height);
    void DrawConfirmation();

    // scan
    std::vector<mesh_doctor::Entry> m_entries;
    std::vector<mesh_doctor::TextureEntry> m_textures;
    std::vector<size_t> m_rows;
    std::vector<size_t> m_texture_rows;
    std::set<std::string> m_selected;
    std::string m_current;
    std::string m_current_texture;
    std::optional<mesh_doctor::Verdict> m_filter;
    ImGuiTextFilter m_search;
    uint32_t m_tab           = 0;
    int m_sort_column        = 4;
    bool m_sort_ascending    = false;
    int m_anchor             = -1;
    bool m_reveal            = false;
    bool m_scanned           = false;
    bool m_checked           = false;
    bool m_textures_scanned  = false;
    bool m_confirm_open      = false;
    std::vector<std::string> m_confirm_paths;

    // work in the background, one task over the files at a time plus the mesh on show
    Task m_task = Task::None;
    std::shared_ptr<mesh_doctor::Progress> m_progress;
    std::future<std::vector<mesh_doctor::Entry>> m_scan_job;
    std::future<std::vector<mesh_doctor::TextureEntry>> m_texture_job;
    std::future<Written> m_write_job;
    std::future<std::shared_ptr<Opened>> m_open_job;
    std::future<std::shared_ptr<Treated>> m_treat_job;
    std::vector<std::future<std::shared_ptr<Treated>>> m_retired;
    std::shared_ptr<std::atomic<bool>> m_treat_cancel;
    std::string m_open_path;
    std::string m_open_next;
    std::string m_message;
    std::string m_error;
    std::shared_ptr<Opened> m_opened;
    std::shared_ptr<Treated> m_treated;
    float m_strength = 1.0f;

    // preview scene, the root is tracked by id because the world can remove it behind our back
    uint64_t m_root_id         = 0;
    uint64_t m_rig_id          = 0;
    uint64_t m_camera_id       = 0;
    uint64_t m_part_ids[2]     = { 0, 0 };
    bool m_root_owned          = false;
    std::string m_asset_id;
    std::string m_scene_path;   // prefab or material on show, empty while a mesh is
    std::shared_ptr<spartan::Mesh> m_meshes[2];
    std::shared_ptr<spartan::RHI_Texture> m_ramp;    // materials only point at their textures, these keep them alive
    std::shared_ptr<spartan::RHI_Texture> m_checker;
    std::shared_ptr<spartan::Material> m_materials[3];
    std::shared_ptr<spartan::Material> m_scene_material;
    std::shared_ptr<spartan::RHI_Texture> m_image;
    spartan::math::Vector3 m_scene_center = spartan::math::Vector3::Zero;
    float m_scene_radius       = 1.0f;
    spartan::Renderer_SecondaryViewBackdrop m_backdrop;
    Show m_show                = Show::Compare;
    Look m_look                = Look::Clay;
    float m_yaw                = 0.65f;
    float m_pitch              = 0.35f;
    float m_zoom               = 1.0f;
    spartan::math::Vector2 m_pan = spartan::math::Vector2::Zero;
    float m_frame_half         = 1.3f; // half the shorter side of the picture at zoom 1, in scene radii
    float m_aspect             = 1.0f;
    uint32_t m_settle          = 0;
    bool m_dirty               = false;
    int m_dragging             = -1;
    std::chrono::steady_clock::time_point m_next_request;
    uint64_t m_world_unloading_handle = 0;
};
