/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========================
#include "widget.h"
#include "world/terrain/terrain_system.h"
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
//===================================

namespace spartan
{
    class Terrain;
}

class FileDialog;

// the terrain authoring window, four questions in four tabs, one action bar that owns every rebuild
class TerrainEditor : public Widget
{
public:
    TerrainEditor(Editor* editor);
    ~TerrainEditor();

    void OnTick() override;
    void OnTickVisible() override;

    static bool IsSculptActive() { return s_sculpt_active; }

private:
    // shape is the land, ground is what it is made of, life is what grows on it, analysis is why
    enum class Mode : uint32_t
    {
        Shape,
        Ground,
        Life,
        Analysis,
        Max
    };

    spartan::Terrain* ResolveTerrain() const;
    int ResolveSelectedTileIndex() const;
    void DrawBrushRing(const spartan::Terrain* terrain, const spartan::math::Vector3& hit) const;
    void TickSculpting();

    void DrawSummary(spartan::Terrain* terrain);
    void DrawActionBar(spartan::Terrain* terrain);
    void DrawOpacity(float width);
    void DrawShape(spartan::Terrain* terrain);
    void DrawBrushTip();
    void DrawSculpt(spartan::Terrain* terrain);
    void DrawGround(spartan::Terrain* terrain);
    void DrawGroundLayer(spartan::Terrain* terrain, uint32_t index);
    void DrawLife(spartan::Terrain* terrain);
    void DrawLifeLayer(spartan::Terrain* terrain, uint32_t index);
    void DrawAnalysis(spartan::Terrain* terrain);
    void DrawNoTerrain();

    void Rebuild(spartan::Terrain* terrain);
    void Rescatter(spartan::Terrain* terrain);
    void Browse(const std::function<void(const std::string&)>& on_selected);
    void TickBrowse();

    // a rule edit schedules the placement rather than asking for a button press, this is what runs it
    void TickScatter();
    // every edit routes through here so the quiet period restarts, which is what collapses a slider
    // drag into one rebuild instead of one per frame
    void MarkScatterDirty();

    Mode m_mode                 = Mode::Shape;
    uint32_t m_ground_selected  = 0;
    uint32_t m_life_selected    = 0;
    // amber on the action bar, what is authored no longer matches what is in the viewport
    bool m_shape_dirty          = false;
    bool m_scatter_dirty        = false;
    // seconds of quiet since the last rule edit, the props are placed again once it runs out
    float m_scatter_timer       = 0.0f;
    // set for as long as a placement is on a worker, a second one would race it over the same tiles
    std::shared_ptr<std::atomic<bool>> m_scatter_running =
        std::make_shared<std::atomic<bool>>(false);
    // the window fades so the terrain stays visible behind it while a rule is being tuned
    float m_opacity             = 1.0f;

    // sculpting
    spartan::TerrainBrush m_brush;
    std::unique_ptr<spartan::TerrainSculptLayer> m_sculpt_before;
    uint64_t m_sculpt_entity_id = 0;
    uint64_t m_sculpt_epoch = 0;
    std::unique_ptr<std::vector<uint8_t>> m_paint_before;
    uint32_t m_paint_layer = 0;
    std::optional<spartan::math::Vector3> m_last_paint_hit;
    float m_paint_opacity = 1.0f;
    bool m_paint_erase = false;
    struct Stamp
    {
        std::string path;
        std::shared_ptr<const std::vector<uint8_t>> pixels;
    };
    std::vector<Stamp> m_stamps;
    uint32_t m_stamp_index = 0;
    std::string m_stamp_error;
    bool m_sculpt_enabled       = false;
    bool m_heights_dirty        = false;
    uint32_t m_flat_resolution  = 256;
    uint32_t m_flat_scale       = 2; // meters between samples of a new flat terrain
    float m_strength_per_second = 20.0f;
    float m_rebuild_timer       = 0.0f;

    // click to browse, the window needs a dialog for the height map and for scatter meshes
    std::unique_ptr<FileDialog> m_dialog;
    std::function<void(const std::string&)> m_dialog_callback;
    bool m_dialog_visible = false;

    inline static bool s_sculpt_active = false;
};
