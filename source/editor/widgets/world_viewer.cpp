/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "editor/selection.h"
#include "world/camera_controller.h"
#include "world_viewer.h"
#include "properties.h"
#include "menu_bar.h"
#include "world/entity.h"
#include "world/world.h"
#include "world/prefab.h"
#include "core/progress_tracker.h"
#include "world/components/light.h"
#include "world/components/audio_source.h"
#include "world/components/physics.h"
#include "world/components/terrain.h"
#include "world/components/camera.h"
#include "physics/physics_world.h"
#include "world/components/particle_system.h"
#include "commands/command_stack.h"
#include "../editor_history.h"
#include "commands/command_entity_delete.h"
#include "input/input.h"
#include "../imgui/imgui_extension.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_properties.h"
#include <unordered_map>
#include <unordered_set>
SP_WARNINGS_OFF
#include "../imgui/source/imgui_stdlib.h"
SP_WARNINGS_ON
//=======================================

//= NAMESPACES =========
using namespace std;
using namespace spartan;
//======================

namespace
{
    Entity* entity_clicked = nullptr;
    Entity* entity_hovered = nullptr;
    ImGuiSp::DragDropPayload drag_drop_payload;
    uint64_t entity_copied_id = 0;
    ImGuiTextFilter entity_filter;
    unordered_set<uint64_t> filtered_entity_ids;
    vector<uint64_t> playback_root_ids;
    uint32_t entity_count       = 0;
    uint32_t filter_match_count = 0;

    // inline rename state
    uint64_t rename_entity_id     = 0;
    bool     rename_request_focus = false;
    string   rename_buffer;
    ImRect selected_entity_rect;
    uint64_t last_selected_entity_id = 0;
    bool selection_from_click        = false;   // track if selection came from user click (no scroll needed)
    Entity* entity_shift_anchor      = nullptr; // anchor entity for shift-click range selection
    vector<Entity*> entities_in_tree_order;     // cached list of entities in display order

    // reorder drag-drop state
    Entity* reorder_target_entity = nullptr; // entity to insert before/after
    bool reorder_insert_after     = false;   // true = insert after, false = insert before
    float reorder_line_y          = 0.0f;    // y position to draw the insertion line
    float reorder_line_x_min      = 0.0f;    // x start of insertion line
    float reorder_line_x_max      = 0.0f;    // x end of insertion line

    // tree expand/collapse animation state per parent entity
    struct TreeAnimState
    {
        float open          = 0.0f;
        float full_height   = 0.0f;
        bool initialized    = false;
        uint64_t last_frame = 0;
    };
    unordered_map<uint64_t, TreeAnimState> tree_anim_states;
    int subtree_closing_depth = 0;
    uint64_t tree_frame_index = 0;

    // helper function to collect all active entities in tree display order (depth-first)
    bool should_show_in_tree(Entity* entity)
    {
        if (!entity)
        {
            return false;
        }

        // transient entities stay visible even when inactive (e.g. pedestrian template)
        if (entity->IsTransient())
        {
            return true;
        }

        return entity->GetActive();
    }

    void CollectEntitiesInTreeOrder(Entity* entity, vector<Entity*>& out_entities)
    {
        if (!should_show_in_tree(entity))
        {
            return;
        }

        out_entities.push_back(entity);

        const vector<Entity*> children = entity->GetChildren();
        for (Entity* child : children)
        {
            CollectEntitiesInTreeOrder(child, out_entities);
        }
    }

    void RefreshEntitiesInTreeOrder()
    {
        entities_in_tree_order.clear();

        static vector<Entity*> root_entities;
        World::GetRootEntities(root_entities);

        for (Entity* entity : root_entities)
        {
            CollectEntitiesInTreeOrder(entity, entities_in_tree_order);
        }
    }

    bool collect_filtered_entities(Entity* entity)
    {
        if (!should_show_in_tree(entity))
        {
            return false;
        }

        entity_count++;

        const bool matches = entity_filter.PassFilter(entity->GetObjectName().c_str()) ||
            (entity->IsTransient() && entity_filter.PassFilter("transient"));
        if (matches)
        {
            filter_match_count++;
        }

        bool descendant_matches = false;
        for (Entity* child : entity->GetChildren())
        {
            descendant_matches |= collect_filtered_entities(child);
        }

        if (matches || descendant_matches)
        {
            filtered_entity_ids.insert(entity->GetObjectId());
            return true;
        }

        return false;
    }

    void prepare_entity_filter(bool playback = false)
    {
        // The hierarchy is read-only during playback. Refresh the count and root
        // list together, keeping IDs so streamed-out entities can disappear safely.
        static double next_refresh = 0.0;
        const bool cache_roots = playback && !entity_filter.IsActive();
        if (cache_roots && !ImGui::IsWindowAppearing() && ImGui::GetTime() < next_refresh)
            return;
        next_refresh = cache_roots ? ImGui::GetTime() + 0.25 : 0.0;
        playback_root_ids.clear();
        filtered_entity_ids.clear();
        entity_count       = 0;
        filter_match_count = 0;

        // hierarchy is mutated on loader workers while ProgressTracker is loading
        if (ProgressTracker::IsLoading())
        {
            return;
        }

        if (!entity_filter.IsActive())
        {
            for (Entity* entity : World::GetEntities())
            {
                entity_count += entity->GetActive() ? 1u : 0u;
                if (cache_roots && !entity->GetParent())
                    playback_root_ids.push_back(entity->GetObjectId());
            }
            return;
        }

        static vector<Entity*> root_entities;
        World::GetRootEntities(root_entities);
        for (Entity* entity : root_entities)
        {
            collect_filtered_entities(entity);
        }
    }

    // select all entities between two entities in tree order (inclusive)
    void SelectEntitiesInRange(Entity* entity_a, Entity* entity_b)
    {
        if (!entity_a || !entity_b)
        {
            return;
        }

        Camera* camera = World::GetCamera();
        if (!camera)
        {
            return;
        }

        RefreshEntitiesInTreeOrder();

        // find indices of both entities
        int index_a = -1;
        int index_b = -1;
        for (int i = 0; i < static_cast<int>(entities_in_tree_order.size()); ++i)
        {
            if (entities_in_tree_order[i]->GetObjectId() == entity_a->GetObjectId())
            {
                index_a = i;
            }
            if (entities_in_tree_order[i]->GetObjectId() == entity_b->GetObjectId())
            {
                index_b = i;
            }
        }

        if (index_a == -1 || index_b == -1)
        {
            return;
        }

        // ensure index_a <= index_b
        if (index_a > index_b)
        {
            std::swap(index_a, index_b);
        }

        // clear current selection and select range
        spartan::Selection::ClearSelection();
        for (int i = index_a; i <= index_b; ++i)
        {
            spartan::Selection::AddToSelection(entities_in_tree_order[i]);
        }
    }

    // instantiate a .prefab file as a new entity in the world
    Entity* instantiate_prefab(const std::string& file_path, Entity* parent = nullptr)
    {
        Entity* entity = World::CreateEntity();
        if (!entity)
        {
            return nullptr;
        }

        // use the prefab file name (without extension) as the entity name
        std::string name = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path);
        entity->SetObjectName(name);

        // load prefab contents (components and children) into the entity
        if (!Prefab::LoadFromFile(file_path, entity))
        {
            SP_LOG_ERROR("Failed to instantiate prefab: %s", file_path.c_str());
            World::RemoveEntity(entity);
            return nullptr;
        }

        // mark the entity as a file prefab so the editor knows about it
        entity->SetPrefabFilePath(file_path);

        // snapshot the loaded hierarchy as the prefab base so later edits persist as overrides
        entity->MarkPrefabBaseline();

        if (parent)
        {
            entity->SetParent(parent);
        }

        editor_history::Created(entity);
        return entity;
    }

    void rename_entity_inline(Entity* entity, float width)
    {
        editor_history::EntityScope history(entity);
        if (rename_request_focus)
        {
            ImGui::SetKeyboardFocusHere();
            rename_request_focus = false;
        }

        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 1));
        ImGui::SetNextItemWidth(width);

        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll;
        const bool committed            = ImGui::InputText("##rename_entity_inline", &rename_buffer, flags);
        const bool deactivated          = ImGui::IsItemDeactivated();
        const bool escape_pressed       = ImGui::IsKeyPressed(ImGuiKey_Escape);

        ImGui::PopStyleVar(2);

        auto try_commit = [&]()
        {
            if (!rename_buffer.empty() && rename_buffer != entity->GetObjectName())
            {
                entity->SetObjectName(rename_buffer);
            }
        };

        if (committed)
        {
            try_commit();
            rename_entity_id = 0;
        }
        else if (escape_pressed)
        {
            rename_entity_id = 0;
        }
        else if (deactivated)
        {
            try_commit();
            rename_entity_id = 0;
        }
    }

    // the same colors the properties panel gives each component, so an entity reads as what it is before its name is read
    ImVec4 component_to_tint(Entity* entity)
    {
        if (entity->GetComponent<Light>())                                        return editor_ui::design::accent_light();
        if (entity->GetComponent<Camera>())                                       return editor_ui::design::accent_camera();
        if (entity->GetComponent<ParticleSystem>())                               return editor_ui::design::accent_particles();
        if (entity->GetComponent<AudioSource>())                                  return editor_ui::design::accent_audio();
        if (entity->GetComponent<Terrain>())                                      return editor_ui::design::accent_terrain();
        if (entity->GetComponentByType(ComponentType::Water))                     return editor_ui::design::accent_water();
        if (entity->GetComponentByType(ComponentType::Spline))                    return editor_ui::design::accent_spline();
        if (entity->GetComponentByType(ComponentType::Navigation))                return editor_ui::design::accent_spline();
        if (entity->GetComponentByType(ComponentType::SplineFollower))            return editor_ui::design::accent_spline_follower();
        if (entity->GetComponentByType(ComponentType::Script))                    return editor_ui::design::accent_script();
        if (entity->GetComponentByType(ComponentType::Text3D))                    return editor_ui::design::accent_text_3d();
        if (entity->GetComponentByType(ComponentType::Volume))                    return editor_ui::design::accent_volume();
        if (entity->GetComponent<Render>())                                       return editor_ui::design::accent_render();
        if (entity->GetComponentByType(ComponentType::Physics))                   return editor_ui::design::accent_physics();
        return ImGui::Style::color_text_muted;
    }

    Icon component_to_image(Entity* entity)
    {
        IconType type   = IconType::Undefined;
        int match_count = 0;

        auto consider = [&](bool present, IconType icon)
        {
            if (!present)
            {
                return;
            }
            type = icon;
            ++match_count;
        };

        if (Light* light = entity->GetComponent<Light>())
        {
            IconType light_icon = IconType::Light;
            switch (light->GetLightType())
            {
                case LightType::Directional: light_icon = IconType::LightDirectional; break;
                case LightType::Point:       light_icon = IconType::LightPoint;       break;
                case LightType::Spot:        light_icon = IconType::LightSpot;        break;
            }
            consider(true, light_icon);
        }
        consider(entity->GetComponent<Camera>() != nullptr, IconType::Camera);
        consider(entity->GetComponent<ParticleSystem>() != nullptr, IconType::Particle);
        consider(entity->GetComponent<AudioSource>() != nullptr, IconType::Audio);
        consider(entity->GetComponent<Terrain>() != nullptr, IconType::Terrain);
        consider(entity->GetComponentByType(ComponentType::Physics) != nullptr, IconType::Physics);
        consider(entity->GetComponentByType(ComponentType::Volume) != nullptr, IconType::Volume);
        consider(entity->GetComponentByType(ComponentType::Script) != nullptr, IconType::Script);
        consider(entity->GetComponentByType(ComponentType::Spline) != nullptr, IconType::Spline);
        consider(entity->GetComponentByType(ComponentType::SplineFollower) != nullptr, IconType::SplineFollower);
        consider(entity->GetComponentByType(ComponentType::SkidMarks) != nullptr, IconType::SkidMarks);
        consider(entity->GetComponentByType(ComponentType::Water) != nullptr, IconType::Water);
        consider(entity->GetComponentByType(ComponentType::Traffic) != nullptr, IconType::Traffic);
        consider(entity->GetComponentByType(ComponentType::Pedestrians) != nullptr, IconType::Pedestrians);
        consider(entity->GetComponentByType(ComponentType::Navigation) != nullptr, IconType::Spline);
        consider(entity->GetComponentByType(ComponentType::SpawnPoint) != nullptr, IconType::SpawnPoint);
        consider(entity->GetComponentByType(ComponentType::CarReset) != nullptr, IconType::CarReset);
        consider(entity->GetComponentByType(ComponentType::Text3D) != nullptr, IconType::Text3D);
        consider(entity->GetComponentByType(ComponentType::Animator) != nullptr, IconType::Animator);
        consider(entity->GetComponentByType(ComponentType::Ragdoll) != nullptr, IconType::Ragdoll);
        consider(entity->GetComponent<Render>() != nullptr, IconType::Model);

        if (match_count > 1)
        {
            return ResourceCache::GetIcon(IconType::Hybrid);
        }

        return ResourceCache::GetIcon(match_count == 1 ? type : IconType::Entity);
    }
}

WorldViewer::WorldViewer(Editor* editor) : Widget(editor)
{
    m_title = "World";
    m_dock  = WidgetDock::Right;
}

void WorldViewer::OnTickVisible()
{
    // loader workers mutate parents/children while ProgressTracker is loading
    if (ProgressTracker::IsLoading())
    {
        ImGui::TextDisabled("loading world...");
        return;
    }

    const bool is_in_game_mode = Engine::IsFlagSet(EngineMode::Playing);
    if (is_in_game_mode)
    {
        entity_clicked   = nullptr;
        entity_hovered   = nullptr;
        rename_entity_id = 0;

        ImGui::TextColored(ImGui::Style::color_warning, "Disabled during playback");
        ImGui::TextDisabled("Stop playback to interact with the hierarchy.");
        ImGui::Separator();
    }

    prepare_entity_filter(is_in_game_mode);

    ImGui::BeginDisabled(is_in_game_mode);
    {
        DrawToolbar();

        ImGui::Separator();
        ImGui::BeginChild("##hierarchy_tree", ImVec2(0.0f, 0.0f), false, ImGuiWindowFlags_HorizontalScrollbar);
        TreeShow();

        // on left click, select entity but only on release
        if (!is_in_game_mode && ImGui::IsMouseReleased(0))
        {
            // make sure that the mouse was released while on the same entity
            if (Entity* entity_clicked_raw = entity_clicked)
            {
                if (Entity* entity_hovered_raw = entity_hovered)
                {
                    if (entity_hovered_raw->GetObjectId() == entity_clicked_raw->GetObjectId())
                    {
                        // mark that selection came from user click (no scroll needed)
                        selection_from_click = true;

                        bool ctrl_held  = Input::GetKey(KeyCode::Ctrl_Left) || Input::GetKey(KeyCode::Ctrl_Right);
                        bool shift_held = Input::GetKey(KeyCode::Shift_Left) || Input::GetKey(KeyCode::Shift_Right);

                        if (shift_held && entity_shift_anchor)
                        {
                            // shift+click: select range between anchor and clicked entity
                            SelectEntitiesInRange(entity_shift_anchor, entity_clicked_raw);
                        }
                        else if (ctrl_held)
                        {
                            // ctrl+click: toggle selection
                            if (Camera* camera = World::GetCamera())
                            {
                                spartan::Selection::ToggleSelection(entity_clicked_raw);
                            }
                        }
                        else
                        {
                            SetSelectedEntity(entity_clicked_raw);
                            entity_shift_anchor = entity_clicked_raw;
                        }
                    }
                }

                entity_clicked = nullptr;
            }
        }

        ImGui::EndChild();
    }
    ImGui::EndDisabled();
}

void WorldViewer::DrawToolbar()
{
    const string count_text = entity_filter.IsActive() ? to_string(filter_match_count) + (filter_match_count == 1 ? " result" : " results") : to_string(entity_count) + (entity_count == 1 ? " entity" : " entities");
    // a tracked caption with the count as a readout on the right, like a label on an instrument
    const float title_width = ImGui::EditorUi::micro_label_width("Scene hierarchy", Editor::font_bold);
    ImGui::EditorUi::micro_label("Scene hierarchy", ImGui::Style::color_text_muted, Editor::font_bold);
    ImGui::PushFont(Editor::font_mono, ImGui::GetFontSize() * 0.9f);
    const float count_width = ImGui::CalcTextSize(count_text.c_str()).x;
    if (ImGui::GetContentRegionAvail().x > title_width + count_width + 24.0f)
    {
        ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - count_width);
        ImGui::TextColored(ImGui::Style::color_text_faint, "%s", count_text.c_str());
    }
    ImGui::PopFont();

    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SetNextItemShortcut(ImGuiMod_Ctrl | ImGuiKey_F, ImGuiInputFlags_Tooltip);
    if (ImGui::InputTextWithHint("##hierarchy_search", "Search entities", entity_filter.InputBuf, IM_ARRAYSIZE(entity_filter.InputBuf), ImGuiInputTextFlags_EscapeClearsAll))
    {
        entity_filter.Build();
        prepare_entity_filter();
    }

}

void WorldViewer::TreeShow()
{
    OnTreeBegin();

    // get window rect for window-level drop target (for unparenting)
    ImVec2 window_pos = ImGui::GetWindowPos();
    ImVec2 cursor_pos = ImGui::GetCursorScreenPos();
    ImVec2 content_avail = ImGui::GetContentRegionAvail();
    ImRect window_rect = ImRect(
        cursor_pos,
        ImVec2(cursor_pos.x + content_avail.x, window_pos.y + ImGui::GetWindowSize().y)
    );

    const bool is_in_game_mode = Engine::IsFlagSet(EngineMode::Playing);
    {
        static vector<Entity*> root_entities;
        if (is_in_game_mode && !entity_filter.IsActive())
        {
            root_entities.clear();
            for (uint64_t id : playback_root_ids)
            {
                if (Entity* root = World::GetEntityById(id); root && !root->GetParent())
                    root_entities.push_back(root);
            }
        }
        else
        {
            World::GetRootEntities(root_entities);
        }

        // iterate over root entities directly, omitting the root node
        for (Entity* entity : root_entities)
        {
            if (should_show_in_tree(entity))
            {
                TreeAddEntity(entity);
            }
        }

        const bool has_no_results = entity_filter.IsActive() && filter_match_count == 0;
        const bool has_no_entities = !entity_filter.IsActive() && entity_count == 0;
        if (has_no_results || has_no_entities)
        {
            const float available_height = ImGui::GetContentRegionAvail().y;
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + max(24.0f, available_height * 0.35f));
            const char* message = has_no_results ? "No entities match your search" : "No entities in this world";
            const float message_width = ImGui::CalcTextSize(message).x;
            ImGui::SetCursorPosX(max(ImGui::GetCursorPosX(), (ImGui::GetWindowWidth() - message_width) * 0.5f));
            ImGui::TextDisabled("%s", message);
        }
    }

    // window-level drop target for reordering (gaps between entities), unparenting (empty space), or prefab instantiation
    if (!is_in_game_mode && ImGui::BeginDragDropTargetCustom(window_rect, ImGui::GetID("##WorldViewerDropTarget")))
    {
        // handle entity reordering/unparenting
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("ENTITY"))
        {
            if (payload->DataSize == sizeof(uint64_t))
            {
                const uint64_t entity_id = *(const uint64_t*)payload->Data;
                if (Entity* dropped_entity = World::GetEntityById(entity_id))
                {
                    editor_history::EntityScope history(dropped_entity);
                    if (reorder_target_entity && dropped_entity->GetObjectId() != reorder_target_entity->GetObjectId())
                    {
                        // reorder: move entity to new position
                        Entity* target_parent = reorder_target_entity->GetParent();
                        Entity* dropped_parent = dropped_entity->GetParent();
                        
                        if (target_parent == dropped_parent)
                        {
                            // same parent - just reorder
                            if (target_parent)
                            {
                                const std::vector<Entity*> children = target_parent->GetChildren();
                                uint32_t target_index = 0;
                                for (uint32_t i = 0; i < children.size(); ++i)
                                {
                                    if (children[i] == reorder_target_entity)
                                    {
                                        target_index = reorder_insert_after ? i + 1 : i;
                                        break;
                                    }
                                }
                                target_parent->MoveChildToIndex(dropped_entity, target_index);
                            }
                            else
                            {
                                // root entities - use the target-relative function
                                World::MoveRootEntityNear(dropped_entity, reorder_target_entity, reorder_insert_after);
                            }
                        }
                        else
                        {
                            // different parents - change parent and reorder
                            dropped_entity->SetParent(target_parent);
                            if (target_parent)
                            {
                                const std::vector<Entity*> children = target_parent->GetChildren();
                                uint32_t target_index = 0;
                                for (uint32_t i = 0; i < children.size(); ++i)
                                {
                                    if (children[i] == reorder_target_entity)
                                    {
                                        target_index = reorder_insert_after ? i + 1 : i;
                                        break;
                                    }
                                }
                                target_parent->MoveChildToIndex(dropped_entity, target_index);
                            }
                        }
                    }
                    else
                    {
                        // no reorder target - unparent the entity
                        dropped_entity->SetParent(nullptr);
                    }
                }
            }
        }

        // handle prefab drop from asset browser - instantiate as a root entity
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(ImGuiSp::GDragDropTypes[static_cast<int>(ImGuiSp::DragPayloadType::Prefab)].data()))
        {
            if (payload->DataSize >= static_cast<int>(sizeof(ImGuiSp::DragDropPayload)))
            {
                const auto* prefab_payload = static_cast<const ImGuiSp::DragDropPayload*>(payload->Data);
                if (prefab_payload->path[0] != '\0')
                {
                    instantiate_prefab(prefab_payload->path);
                }
            }
        }

        ImGui::EndDragDropTarget();
    }

    // draw reorder insertion line indicator
    if (!is_in_game_mode && reorder_target_entity && ImGui::GetDragDropPayload() && ImGui::GetDragDropPayload()->IsDataType("ENTITY"))
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 line_color = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
        dl->AddLine(ImVec2(reorder_line_x_min, reorder_line_y), ImVec2(reorder_line_x_max, reorder_line_y), line_color, 2.0f);
    }

    if (!is_in_game_mode)
    {
        OnTreeEnd();
    }
}

void WorldViewer::OnTreeBegin()
{
    entity_hovered        = nullptr;
    reorder_target_entity = nullptr;
    subtree_closing_depth = 0;
    ++tree_frame_index;

    if (entity_count == 0)
    {
        tree_anim_states.clear();
    }
    else if ((tree_frame_index % 120) == 0 && !tree_anim_states.empty())
    {
        for (auto it = tree_anim_states.begin(); it != tree_anim_states.end(); )
        {
            if (tree_frame_index - it->second.last_frame > 120)
            {
                it = tree_anim_states.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
}

void WorldViewer::OnTreeEnd()
{
    HandleKeyShortcuts();
    HandleClicking();
    Popups();
}

void WorldViewer::TreeAddEntity(Entity* entity)
{
    // early exit if entity is null
    if (!should_show_in_tree(entity))
    {
        return;
    }

    if (entity_filter.IsActive() && filtered_entity_ids.find(entity->GetObjectId()) == filtered_entity_ids.end())
    {
        return;
    }

    // set up tree node flags - we handle highlighting manually, so no SpanFullWidth or Selected
    ImGuiTreeNodeFlags node_flags            = ImGuiTreeNodeFlags_AllowOverlap | ImGuiTreeNodeFlags_OpenOnArrow;
    const vector<Entity*> children = entity->GetChildren();
    bool has_children = any_of(children.begin(), children.end(), [](Entity* child)
    {
        return should_show_in_tree(child);
    });
    if (entity_filter.IsActive())
    {
        has_children = any_of(children.begin(), children.end(), [](Entity* child)
        {
            return should_show_in_tree(child) &&
                   filtered_entity_ids.find(child->GetObjectId()) != filtered_entity_ids.end();
        });
    }
    if (!has_children)
    {
        node_flags |= ImGuiTreeNodeFlags_Leaf;
    }

    const bool is_in_game_mode = Engine::IsFlagSet(EngineMode::Playing);

    // handle selection (multi-select support)
    Camera* camera = World::GetCamera();
    const bool is_selected  = camera && spartan::Selection::IsSelected(entity);
    Entity* primary_selected = camera ? spartan::Selection::GetSelectedEntity() : nullptr;
    const bool first_time_selected = is_selected && primary_selected && primary_selected->GetObjectId() != last_selected_entity_id;

    // auto-expand for selected descendants
    if (!is_in_game_mode && primary_selected && primary_selected->IsDescendantOf(entity) && primary_selected->GetObjectId() != last_selected_entity_id)
    {
        ImGui::SetNextItemOpen(true);
    }
    else if (entity_filter.IsActive() && has_children)
    {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    }

    // use draw list channels to draw highlight behind tree node content
    // channel 0 = background (highlight), channel 1 = foreground (tree node, icon, text)
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1); // draw tree node on foreground

    // disable imgui's built-in tree node hover/selection colors - we draw our own
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
    // imgui's filled arrow is hidden, a stroked chevron is drawn in its place below
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));

    // start tree node
    const uint64_t entity_id = entity->GetObjectId();
    const void* node_id      = reinterpret_cast<void*>(entity_id);
    const bool is_node_open  = ImGui::TreeNodeEx(node_id, node_flags, "%s", "");

    ImGui::PopStyleColor(4);

    // update snappy accordion expand/collapse animation (0 = closed, 1 = open)
    float open_anim = is_node_open ? 1.0f : 0.0f;
    if (has_children)
    {
        TreeAnimState& anim = tree_anim_states[entity_id];
        anim.last_frame     = tree_frame_index;
        const float target  = is_node_open ? 1.0f : 0.0f;
        if (!anim.initialized || entity_filter.IsActive())
        {
            anim.open        = target;
            anim.initialized = true;
        }
        else if (anim.open != target)
        {
            const float dt = clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);
            anim.open     += (target - anim.open) * (1.0f - expf(-20.0f * dt));
            if (fabsf(target - anim.open) < 0.004f)
            {
                anim.open = target;
            }
        }
        open_anim = anim.open;
    }

    const bool is_interactive = !is_in_game_mode && subtree_closing_depth == 0;

    // get the full tree node rect (including arrow) for hover detection
    ImVec2 tree_node_min = ImGui::GetItemRectMin();
    ImVec2 tree_node_max = ImGui::GetItemRectMax();

    if (has_children)
    {
        const float font_size  = ImGui::GetFontSize();
        const ImVec2 center    = ImVec2(IM_ROUND(tree_node_min.x + ImGui::GetStyle().FramePadding.x + font_size * 0.5f), IM_ROUND((tree_node_min.y + tree_node_max.y) * 0.5f));
        const float hit        = font_size * 0.8f;
        const bool hovered     = is_interactive && ImGui::IsMouseHoveringRect(ImVec2(center.x - hit, tree_node_min.y), ImVec2(center.x + hit, tree_node_max.y));
        const ImVec4 tint      = hovered ? ImGui::Style::color_text : ImGui::Style::color_text_muted;
        ImGui::EditorUi::draw_chevron(dl, center, font_size * 0.5f, open_anim, tint);
    }

    // scroll to selected entity, but only if selection was programmatic (not from user click)
    if (!is_in_game_mode && first_time_selected && primary_selected)
    {
        if (!selection_from_click)
        {
            ImGui::SetScrollHereY(0.25f);
        }
        last_selected_entity_id = primary_selected->GetObjectId();
        selection_from_click    = false; // reset after handling
    }

    // set up row for interaction
    ImGui::SameLine();
    const ImVec2 row_pos   = ImGui::GetCursorScreenPos();
    const float row_height = ImGui::GetTextLineHeightWithSpacing();
    
    // calculate content width (icon + text only)
    // Match the label height so icons remain legible without increasing row spacing.
    const float icon_size    = ImGui::GetTextLineHeight();
    const bool is_transient  = entity->IsTransient();
    const string display_name = is_transient
        ? (entity->GetObjectName() + " (transient)")
        : entity->GetObjectName();
    const float text_width   = ImGui::CalcTextSize(display_name.c_str()).x;
    const float content_width = max(icon_size + ImGui::GetStyle().ItemSpacing.x + text_width, ImGui::GetContentRegionAvail().x);
    
    // calculate content rect (icon + text area only) for hover detection and highlighting
    ImVec2 content_min = ImVec2(row_pos.x, tree_node_min.y);
    ImVec2 content_max = ImVec2(row_pos.x + content_width, tree_node_min.y + row_height);
    
    // check for reorder position when dragging (top/bottom edge of row)
    bool is_in_reorder_zone = false;
    const ImGuiPayload* active_payload = ImGui::GetDragDropPayload();
    if (is_interactive && active_payload && active_payload->IsDataType("ENTITY"))
    {
        ImVec2 mouse_pos = ImGui::GetMousePos();
        float row_top = tree_node_min.y;
        float row_bottom = tree_node_min.y + row_height;
        float reorder_zone = row_height * 0.35f; // top/bottom 35% of row for reordering
        
        // check if mouse is in this row's vertical range
        if (mouse_pos.y >= row_top && mouse_pos.y <= row_bottom)
        {
            // check if mouse is in top zone (insert before) or bottom zone (insert after)
            if (mouse_pos.y < row_top + reorder_zone)
            {
                reorder_target_entity = entity;
                reorder_insert_after = false;
                reorder_line_y = row_top;
                reorder_line_x_min = tree_node_min.x;
                reorder_line_x_max = tree_node_min.x + ImGui::GetContentRegionAvail().x + (row_pos.x - tree_node_min.x);
                is_in_reorder_zone = true;
            }
            else if (mouse_pos.y > row_bottom - reorder_zone)
            {
                reorder_target_entity = entity;
                reorder_insert_after = true;
                reorder_line_y = row_bottom;
                reorder_line_x_min = tree_node_min.x;
                reorder_line_x_max = tree_node_min.x + ImGui::GetContentRegionAvail().x + (row_pos.x - tree_node_min.x);
                is_in_reorder_zone = true;
            }
        }
    }

    // check hover on content area only (but not when in reorder zone during drag)
    bool is_row_hovered = is_interactive && ImGui::IsMouseHoveringRect(content_min, content_max, true);
    if (is_row_hovered && !is_in_reorder_zone)
    {
        entity_hovered = entity;
    }
    
    // draw selection or hover highlight on background channel (content area only)
    // don't draw hover highlight when in reorder zone - only show the line
    bool show_hover_highlight = is_row_hovered && !is_in_reorder_zone;
    if (is_selected || show_hover_highlight)
    {
        // the highlight spans the whole panel and its accent bar lives in the window padding, clear of arrows and icons
        const ImGuiWindow* window = ImGui::GetCurrentWindow();
        const float inset         = ImGui::GetStyle().WindowPadding.x * 0.5f;
        const ImVec2 row_min      = ImVec2(ImMax(window->WorkRect.Min.x - inset, dl->GetClipRectMin().x), content_min.y);
        const ImVec2 row_max      = ImVec2(ImMin(window->WorkRect.Max.x + inset, dl->GetClipRectMax().x), content_max.y);
        dl->ChannelsSetCurrent(0); // background channel
        ImGui::EditorUi::draw_row_highlight(row_min, row_max, show_hover_highlight, is_selected);
        dl->ChannelsSetCurrent(1); // back to foreground
    }

    // handle clicking and drag-and-drop
    // use reduced height to leave gaps for reorder drop zones (handled by window-level target)
    ImGui::PushID(node_id);
    const float reorder_gap = row_height * 0.3f; // 30% gap at top/bottom for reordering
    const float button_height = row_height - reorder_gap;
    const float button_y_offset = reorder_gap * 0.5f;
    
    // add vertical offset for the button
    ImGui::SetCursorScreenPos(ImVec2(row_pos.x, row_pos.y + button_y_offset));
    ImGui::InvisibleButton("row_btn", ImVec2(content_width, button_height));

    // drag source
    if (is_interactive)
    {
        if (ImGui::BeginDragDropSource())
        {
            uint64_t entity_id = entity->GetObjectId();
            ImGui::SetDragDropPayload("ENTITY", &entity_id, sizeof(uint64_t));
            ImGui::Text("%s", entity->GetObjectName().c_str());
            ImGui::EndDragDropSource();
        }
    }

    // drop target - handles parenting (middle zone) and prefab instantiation
    // reordering is handled by window-level drop target in the gaps
    if (is_interactive && ImGui::BeginDragDropTarget())
    {
        // entity parenting
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("ENTITY"))
        {
            if (payload->DataSize != sizeof(uint64_t))
            {
                SP_LOG_ERROR("Invalid drag-and-drop payload size for entity.");
            }
            else
            {
                const uint64_t entity_id = *(const uint64_t*)payload->Data;
                if (Entity* dropped_entity = World::GetEntityById(entity_id))
                {
                    editor_history::EntityScope history(dropped_entity);
                    if (dropped_entity->GetObjectId() != entity->GetObjectId())
                    {
                        // Reject cycles instead of silently rearranging other descendants.
                        if (entity->IsDescendantOf(dropped_entity))
                        {
                            SP_LOG_WARNING("Cannot parent an entity to its own descendant.");
                        }
                        else
                        {
                            dropped_entity->SetParent(entity);
                        }
                    }
                }
                else
                {
                    SP_LOG_WARNING("Dropped entity with ID %llu not found.", entity_id);
                }
            }
        }

        // prefab drop from asset browser - instantiate as a child of the target entity
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(ImGuiSp::GDragDropTypes[static_cast<int>(ImGuiSp::DragPayloadType::Prefab)].data()))
        {
            if (payload->DataSize >= static_cast<int>(sizeof(ImGuiSp::DragDropPayload)))
            {
                const auto* prefab_payload = static_cast<const ImGuiSp::DragDropPayload*>(payload->Data);
                if (prefab_payload->path[0] != '\0')
                {
                    instantiate_prefab(prefab_payload->path, entity);
                }
            }
        }

        ImGui::EndDragDropTarget();
    }
    ImGui::PopID();

    // draw icon (still on foreground channel)
    const Icon entry       = component_to_image(entity);
    float next_x           = row_pos.x;
    if (entry.texture)
    {
        const float y_offset  = (row_height - icon_size) * 0.5f;
        ImVec2 icon_min       = ImVec2(
            row_pos.x,
            content_min.y + y_offset
        );
        ImVec2 icon_max       = ImVec2(icon_min.x + icon_size, icon_min.y + icon_size);
        const ImVec4 icon_tint = is_in_game_mode
            ? ImGui::EditorUi::alpha(ImGui::Style::color_text_muted, 0.75f)
            : (is_selected ? ImGui::Style::lerp(component_to_tint(entity), ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.25f) : ImGui::EditorUi::alpha(component_to_tint(entity), 0.85f));
        dl->AddImage(reinterpret_cast<ImTextureID>(entry.texture), icon_min, icon_max,
            ImVec2(entry.uv_min.x, entry.uv_min.y), ImVec2(entry.uv_max.x, entry.uv_max.y),
            ImGui::EditorUi::color(icon_tint));
        next_x                = icon_max.x + ImGui::GetStyle().ItemSpacing.x;
    }

    // draw text (still on foreground channel) skipped while inline renaming this entity
    const bool is_renaming_this = rename_entity_id == entity->GetObjectId();
    const ImVec2 text_pos = ImVec2(
        next_x,
        content_min.y +
        (row_height - ImGui::GetTextLineHeight()) * 0.5f
    );
    if (!is_renaming_this)
    {
        // muted label so runtime-only entities are easy to spot
        const ImU32 text_color = is_transient
            ? ImGui::EditorUi::color(ImVec4(150.0f / 255.0f, 150.0f / 255.0f, 160.0f / 255.0f, 200.0f / 255.0f))
            : ImGui::GetColorU32(ImGuiCol_Text);
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text_pos, text_color, display_name.c_str());
    }

    // merge channels before processing children (they will have their own channel splits)
    dl->ChannelsMerge();

    // inline rename input drawn on top of where the label would go
    if (is_renaming_this)
    {
        ImGui::SetCursorScreenPos(ImVec2(
            next_x,
            content_min.y +
            (row_height - ImGui::GetFrameHeight()) * 0.5f
        ));
        const float available_width = ImGui::GetContentRegionAvail().x;
        rename_entity_inline(entity, available_width);
    }

    // note: selection is handled in OnTickVisible on mouse release to avoid double-selection

    // recursively add children with snappy accordion slide + fade animation
    const bool animating     = has_children && open_anim > 0.004f && open_anim < 0.996f;
    const bool draw_children = has_children && (is_node_open || animating);
    if (draw_children)
    {
        if (!is_node_open)
        {
            // match TreeNodeEx indent and ID stack so nested expanded children stay intact while collapsing
            ImGui::TreePush(node_id);
            ++subtree_closing_depth;
        }

        const float prev_full_h      = tree_anim_states[entity_id].full_height;
        ImGuiWindow* window          = ImGui::GetCurrentWindow();
        const ImVec2 children_start  = ImGui::GetCursorScreenPos();
        const float prev_cursor_max  = window->DC.CursorMaxPos.y;
        const float max_anim_h       = max(window->Size.y + row_height * 2.0f, 360.0f);
        float slide_up               = 0.0f;

        if (animating)
        {
            const float est_full_h = prev_full_h > 0.0f ? prev_full_h : static_cast<float>(children.size()) * row_height;
            const float clip_h     = IM_ROUND(min(est_full_h, max_anim_h) * open_anim);
            slide_up               = (1.0f - open_anim) * min(ImGui::EditorUi::scaled(8.0f), est_full_h * 0.20f);

            ImGui::PushClipRect(
                ImVec2(window->ClipRect.Min.x, children_start.y),
                ImVec2(window->ClipRect.Max.x, children_start.y + clip_h),
                true
            );
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * clamp(open_anim * 1.15f, 0.0f, 1.0f));
            ImGui::SetCursorScreenPos(ImVec2(children_start.x, children_start.y - slide_up));
        }

        bool early_stopped = false;
        for (const auto& child : children)
        {
            TreeAddEntity(World::GetEntityById(child->GetObjectId()));
            if (animating && prev_full_h > 0.0f && ImGui::GetCursorScreenPos().y > children_start.y + max_anim_h + row_height)
            {
                early_stopped = true;
                break;
            }
        }

        const float measured_h = max(0.0f, ImGui::GetCursorScreenPos().y - (children_start.y - slide_up));
        float full_h           = prev_full_h;
        if (!early_stopped && measured_h > 0.0f)
        {
            tree_anim_states[entity_id].full_height = measured_h;
            full_h = measured_h;
        }

        if (animating)
        {
            ImGui::PopStyleVar();
            ImGui::PopClipRect();

            const float effective_h = full_h > 0.0f ? full_h : measured_h;
            const float visible_h   = IM_ROUND(min(effective_h, max_anim_h) * open_anim);
            window->DC.CursorMaxPos.y      = max(prev_cursor_max, children_start.y + visible_h);
            window->DC.CursorPosPrevLine.y = children_start.y + visible_h;
            ImGui::SetCursorScreenPos(ImVec2(children_start.x, children_start.y + visible_h));
        }

        if (!is_node_open)
        {
            --subtree_closing_depth;
        }
        ImGui::TreePop();
    }
    else if (is_node_open)
    {
        ImGui::TreePop();
    }
}

void WorldViewer::HandleClicking()
{
    const auto is_window_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    const auto left_click        = ImGui::IsMouseClicked(0);
    const auto right_click       = ImGui::IsMouseClicked(1);
    const auto double_click      = ImGui::IsMouseDoubleClicked(0);

    // since we are handling clicking manually, we must ensure we are inside the window
    if (!is_window_hovered)
    {
        return;
    }

    // double-click on item - Focus camera on entity
    if (double_click && entity_hovered)
    {
        selection_from_click = true;
        SetSelectedEntity(entity_hovered);
        entity_shift_anchor = entity_hovered;
        if (Camera* camera = World::GetCamera())
        {
            spartan::CameraController::Get(*camera).Focus(spartan::Selection::GetSelectedEntity(), spartan::Selection::GetSelectedInstance());
        }
        return; // don't process as regular click
    }

    // left click on item - Don't select yet
    if (left_click && entity_hovered)
    {
        entity_clicked = entity_hovered;
    }

    // right click on item - Select and show context menu
    if (ImGui::IsMouseClicked(1))
    {
        if (entity_hovered)
        {
            // if entity is not already selected, select it (replacing current selection)
            // if already selected, keep the current selection for multi-entity context menu
            if (Camera* camera = World::GetCamera())
            {
                if (!spartan::Selection::IsSelected(entity_hovered))
                {
                    selection_from_click = true;
                    SetSelectedEntity(entity_hovered);
                    entity_shift_anchor = entity_hovered;
                }
            }
        }

        ImGui::OpenPopup("##HierarchyContextMenu");
    }

    // clicking on empty space - Clear selection (only if Ctrl not held)
    if ((left_click || right_click) && !entity_hovered)
    {
        bool ctrl_held = Input::GetKey(KeyCode::Ctrl_Left) || Input::GetKey(KeyCode::Ctrl_Right);
        if (!ctrl_held)
        {
            SetSelectedEntity(nullptr);
            entity_shift_anchor = nullptr;
        }
    }
}

void WorldViewer::SetSelectedEntity(Entity* entity)
{
    // while in game mode the tree is not interactive, so don't allow selection
    bool is_in_game_mode = Engine::IsFlagSet(EngineMode::Playing);
    if (is_in_game_mode)
    {
        return;
    }

    if (Camera* camera = World::GetCamera())
    {
        spartan::Selection::SetSelectedEntity(entity);
    }

    Properties::ClearMaterialInspection();
}

void WorldViewer::Popups()
{
    PopupContextMenu();
}

void WorldViewer::PopupContextMenu() const
{
    if (!ImGui::BeginPopup("##HierarchyContextMenu"))
    {
        return;
    }

    // get selected entities
    Camera* camera = World::GetCamera();
    Entity* selected_entity = camera ? spartan::Selection::GetSelectedEntity() : nullptr;
    uint32_t selected_count = camera ? spartan::Selection::GetSelectedEntityCount() : 0;

    const bool on_entity = selected_entity != nullptr;
    const bool multiple_selected = selected_count > 1;

    // show selection count if multiple
    if (multiple_selected)
    {
        ImGui::Text("%d entities selected", selected_count);
        ImGui::Separator();
    }

    if (ImGui::MenuItem("Copy") && on_entity && !multiple_selected)
    {
        entity_copied_id = selected_entity->GetObjectId();
    }

    Entity* entity_copied = World::GetEntityById(entity_copied_id);
    if (ImGui::MenuItem("Paste") && entity_copied)
    {
        Entity* cloned = entity_copied->Clone();
        if (cloned)
        {
            cloned->SetParent(entity_copied->GetParent());

            // find next available copy number
            const std::string& base_name = entity_copied->GetObjectName();
            uint32_t copy_number = 1;
            bool found = true;
            while (found)
            {
                found = false;
                std::string test_name = base_name + "_" + std::to_string(copy_number);
                for (Entity* entity : World::GetEntities())
                {
                    if (entity->GetObjectName() == test_name)
                    {
                        found = true;
                        copy_number++;
                        break;
                    }
                }
            }
            cloned->SetObjectName(base_name + "_" + std::to_string(copy_number));
            editor_history::Created(cloned);
        }
    }

    if (ImGui::MenuItem("Rename") && on_entity && !multiple_selected)
    {
        rename_entity_id     = selected_entity->GetObjectId();
        rename_request_focus = true;
        rename_buffer        = selected_entity->GetObjectName();
    }

    if (ImGui::MenuItem("Focus") && on_entity)
    {
        spartan::CameraController::Get(*World::GetCamera()).Focus(spartan::Selection::GetSelectedEntity(), spartan::Selection::GetSelectedInstance());
    }

    // delete shows count if multiple selected
    std::string delete_label = multiple_selected ? "Delete (" + std::to_string(selected_count) + ")" : "Delete";
    if (ImGui::MenuItem(delete_label.c_str(), "Delete") && on_entity)
    {
        if (multiple_selected)
        {
            // delete all selected entities
            std::vector<Entity*> to_delete = spartan::Selection::GetSelectedEntities();
            editor_history::Deleted(to_delete);
            spartan::Selection::ClearSelection();
        }
        else
        {
            ActionEntityDelete(selected_entity);
        }
    }
    ImGui::Separator();

    // EMPTY
    if (ImGui::MenuItem("Create Empty"))
    {
        ActionEntityCreateEmpty();
    }

    if (!Engine::IsFlagSet(EngineMode::Playing) && ImGui::MenuItem("Race Meet"))
    {
        if (Camera* camera = World::GetCamera())
        {
            Entity* eye = camera->GetEntity();
            math::Vector3 position;
            if (!PhysicsWorld::RaycastStatic(eye->GetPosition(), eye->GetForward(), 2000.f, position))
                position = eye->GetPosition() + eye->GetForward() * 10.f;

            Entity* meet = World::CreateEntity();
            meet->SetObjectName("Race Meet");
            meet->AddTag("race_meet");
            meet->SetPosition(position);
            editor_history::Created(meet);
            spartan::Selection::SetSelectedEntity(meet);
        }
    }

    // 3D OBJECTS
    if (ImGui::BeginMenu("3D Objects"))
    {
        if (ImGui::MenuItem("Cube"))
        {
            ActionEntityCreateCube();
        }
        else if (ImGui::MenuItem("Quad"))
        {
            ActionEntityCreateQuad();
        }
        else if (ImGui::MenuItem("Sphere"))
        {
            ActionEntityCreateSphere();
        }
        else if (ImGui::MenuItem("Cylinder"))
        {
            ActionEntityCreateCylinder();
        }
        else if (ImGui::MenuItem("Cone"))
        {
            ActionEntityCreateCone();
        }

        ImGui::EndMenu();
    }

    // CAMERA
    if (ImGui::BeginMenu("Camera"))
    {
        if (ImGui::MenuItem("Camera"))
        {
            ActionEntityCreateCamera();
        }
        else if (ImGui::MenuItem("First Person Camera"))
        {
            ActionEntityCreateFirstPersonCamera();
        }

        ImGui::EndMenu();
    }

    // LIGHT
    if (ImGui::BeginMenu("Light"))
    {
        if (ImGui::MenuItem("Directional"))
        {
            ActionEntityCreateLightDirectional();
        }
        else if (ImGui::MenuItem("Point"))
        {
            ActionEntityCreateLightPoint();
        }
        else if (ImGui::MenuItem("Spot"))
        {
            ActionEntityCreateLightSpot();
        }
        else if (ImGui::MenuItem("Area"))
        {
            ActionEntityCreateLightArea();
        }

        ImGui::EndMenu();
    }

    // PHYSICS
    if (ImGui::BeginMenu("Physics"))
    {
        if (ImGui::MenuItem("Physics Body"))
        {
            ActionEntityCreatePhysicsBody();
        }

        ImGui::EndMenu();
    }

    // AUDIO
    if (ImGui::BeginMenu("Audio"))
    {
        if (ImGui::MenuItem("Audio Source"))
        {
            ActionEntityCreateAudioSource();
        }

        ImGui::EndMenu();
    }

    // TERRAIN
    if (ImGui::MenuItem("Terrain"))
    {
        ActionEntityCreateTerrain();
    }

    ImGui::EndPopup();
}

void WorldViewer::HandleKeyShortcuts()
{
    // skip engine shortcuts while renaming, typing, flying the camera or playing
    if (rename_entity_id != 0 || ImGuiSp::editor_shortcuts_blocked())
    {
        return;
    }

    // Delete - deletes all selected entities
    if (Input::GetKeyDown(KeyCode::Delete))
    {
        if (Camera* camera = World::GetCamera())
        {
            // copy the vector since we're modifying it
            std::vector<Entity*> to_delete = spartan::Selection::GetSelectedEntities();
            editor_history::Deleted(to_delete);
            spartan::Selection::ClearSelection();
        }
    }

    // ctrl s is owned by the menu bar, handling it here too fired two saves per press

    // Load: Ctrl + L
    if (Input::GetKey(KeyCode::Ctrl_Left) && Input::GetKeyDown(KeyCode::L))
    {
        MenuBar::ShowWorldLoadDialog();
    }

    // Copy: Ctrl + C
    if (Input::GetKey(KeyCode::Ctrl_Left) && Input::GetKeyDown(KeyCode::C))
    {
        if (Camera* camera = World::GetCamera())
        {
            if (Entity* selected_entity = spartan::Selection::GetSelectedEntity())
            {
                entity_copied_id = selected_entity->GetObjectId();
            }
        }
    }

    // Paste: Ctrl + V
    if (Input::GetKey(KeyCode::Ctrl_Left) && Input::GetKeyDown(KeyCode::V))
    {
        Entity* entity_copied = World::GetEntityById(entity_copied_id);
        if (entity_copied)
        {
            Entity* cloned = entity_copied->Clone();
            if (cloned)
            {
                cloned->SetParent(entity_copied->GetParent());

                // find next available copy number
                const std::string& base_name = entity_copied->GetObjectName();
                uint32_t copy_number = 1;
                bool found = true;
                while (found)
                {
                    found = false;
                    std::string test_name = base_name + "_" + std::to_string(copy_number);
                    for (Entity* entity : World::GetEntities())
                    {
                        if (entity->GetObjectName() == test_name)
                        {
                            found = true;
                            copy_number++;
                            break;
                        }
                    }
                }
                cloned->SetObjectName(base_name + "_" + std::to_string(copy_number));
            editor_history::Created(cloned);
            }
        }
    }
}

void WorldViewer::ActionEntityDelete(Entity* entity)
{
    SP_ASSERT_MSG(entity != nullptr, "Entity is null");

    // check if entity still exists (might have been deleted as a child of another entity)
    if (!World::EntityExists(entity))
    {
        return;
    }

    // create undo command (stores entity state before deletion)
    auto command = std::make_shared<CommandEntityDelete>(entity);

    // delete the entity
    command->OnApply();

    // push to undo stack
    CommandStack::Push(command);
}

Entity* WorldViewer::ActionEntityCreateEmpty()
{
    Entity* entity = World::CreateEntity();
    
    if (Camera* camera = World::GetCamera())
    {
        if (Entity* selected_entity = spartan::Selection::GetSelectedEntity())
        {
            entity->SetParent(selected_entity);
        }
    }

    editor_history::Created(entity);
    return entity;
}

void WorldViewer::ActionEntityCreateCube()
{
    auto entity = ActionEntityCreateEmpty();
    auto render = entity->AddComponent<Render>();
    render->SetMesh(MeshType::Cube);
    render->SetDefaultMaterial();
    entity->AddComponent<Physics>()->SetBodyType(BodyType::Box);
    entity->SetObjectName("Cube");
}

void WorldViewer::ActionEntityCreateQuad()
{
    auto entity = ActionEntityCreateEmpty();
    auto render = entity->AddComponent<Render>();
    render->SetMesh(MeshType::Quad);
    render->SetDefaultMaterial();
    entity->AddComponent<Physics>()->SetBodyType(BodyType::Plane);
    entity->SetObjectName("Quad");
}

void WorldViewer::ActionEntityCreateSphere()
{
    auto entity = ActionEntityCreateEmpty();
    auto render = entity->AddComponent<Render>();
    render->SetMesh(MeshType::Sphere);
    render->SetDefaultMaterial();
    entity->AddComponent<Physics>()->SetBodyType(BodyType::Sphere);
    entity->SetObjectName("Sphere");
}

void WorldViewer::ActionEntityCreateCylinder()
{
    auto entity = ActionEntityCreateEmpty();
    auto render = entity->AddComponent<Render>();
    render->SetMesh(MeshType::Cylinder);
    render->SetDefaultMaterial();
    entity->AddComponent<Physics>()->SetBodyType(BodyType::Capsule);
    entity->SetObjectName("Cylinder");
}

void WorldViewer::ActionEntityCreateCone()
{
    auto entity = ActionEntityCreateEmpty();
    auto render = entity->AddComponent<Render>();
    render->SetMesh(MeshType::Cone);
    render->SetDefaultMaterial();
    entity->AddComponent<Physics>()->SetBodyType(BodyType::Mesh);
    entity->SetObjectName("Cone");
}

void WorldViewer::ActionEntityCreateCamera()
{
    auto entity = ActionEntityCreateEmpty();
    entity->AddComponent<Camera>();
    entity->SetObjectName("Camera");
    entity->SetPosition(math::Vector3(0.0f, 3.0f, -5.0f));
}

void WorldViewer::ActionEntityCreateFirstPersonCamera()
{
    Entity* body = ActionEntityCreateEmpty();
    body->SetObjectName("physics_body_camera");
    body->SetPosition(math::Vector3(0.0f, 2.0f, -5.0f));

    Physics* physics = body->AddComponent<Physics>();
    physics->SetFriction(1.0f);
    physics->SetFrictionRolling(0.8f);
    physics->SetRestitution(0.1f);
    physics->SetBodyType(BodyType::Controller);

    Entity* camera_entity = World::CreateEntity();
    camera_entity->SetObjectName("component_camera");
    camera_entity->SetParent(body);
    camera_entity->SetPositionLocal(physics->GetControllerTopLocal());
    camera_entity->AddComponent<Camera>();
}

void WorldViewer::ActionEntityCreateTerrain()
{
    auto entity = ActionEntityCreateEmpty();
    entity->AddComponent<Terrain>();
    entity->SetObjectName("Terrain");
}

void WorldViewer::ActionEntityCreateLightDirectional()
{
    auto entity = ActionEntityCreateEmpty();
    entity->AddComponent<Light>()->SetLightType(LightType::Directional);
    entity->SetObjectName("Directional");
}

void WorldViewer::ActionEntityCreateLightPoint()
{
    auto entity = ActionEntityCreateEmpty();
    entity->SetObjectName("Point");

    Light* light = entity->AddComponent<Light>();
    light->SetLightType(LightType::Point);
    light->SetIntensity(LightIntensity::bulb_150_watt);
}

void WorldViewer::ActionEntityCreateLightSpot()
{
    auto entity = ActionEntityCreateEmpty();
    entity->SetObjectName("Spot");

    Light* light = entity->AddComponent<Light>();
    light->SetLightType(LightType::Spot);
    light->SetIntensity(LightIntensity::bulb_150_watt);
}

void WorldViewer::ActionEntityCreateLightArea()
{
    auto entity = ActionEntityCreateEmpty();
    entity->SetObjectName("Area");

    Light* light = entity->AddComponent<Light>();
    light->SetLightType(LightType::Area);
    light->SetIntensity(LightIntensity::bulb_150_watt);
}

void WorldViewer::ActionEntityCreatePhysicsBody()
{
    auto entity = ActionEntityCreateEmpty();
    entity->AddComponent<Physics>();
    entity->SetObjectName("Physics");
}

void WorldViewer::ActionEntityCreateAudioSource()
{
    auto entity = ActionEntityCreateEmpty();
    entity->AddComponent<AudioSource>();
    entity->SetObjectName("Audio Source");
}
