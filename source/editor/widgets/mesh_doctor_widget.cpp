/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "mesh_doctor_widget.h"
#include "preview_rig.h"
#include "../editor.h"
#include "../imgui/imgui_extension.h"
#include "../imgui/imgui_style.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_properties.h"
#include "core/event.h"
#include "core/progress_tracker.h"
#include "core/thread_pool.h"
#include "display/display.h"
#include "file_system/file_system.h"
#include "geometry/mesh.h"
#include "mcp/mcp_json.h"
#include "rendering/materials/material.h"
#include "rendering/renderer.h"
#include "resource/resource_cache.h"
#include "rhi/texture.h"
#include "world/entity.h"
#include "world/prefab.h"
#include "world/world.h"
#include "world/components/camera.h"
#include "world/components/render.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan;
using namespace spartan::math;
using mesh_doctor::Entry;
using mesh_doctor::TextureEntry;
using mesh_doctor::Verdict;
//============================

namespace mesh_doctor_ui
{
    namespace style   = ImGui::Style;
    namespace toolbar = editor_ui::toolbar;
    namespace format  = editor_ui::format;

    constexpr float fov_degrees = 50.0f;
    constexpr float pair_gap    = 0.12f; // between the two meshes, their radius is one

    float scaled(const float value)
    {
        return ImGui::EditorUi::scaled(value);
    }

    const char* label(const Verdict verdict)
    {
        switch (verdict)
        {
            case Verdict::Healthy:  return "Healthy";
            case Verdict::Heavy:    return "Heavy";
            case Verdict::Critical: return "Critical";
            case Verdict::Treated:  return "Optimized";
            case Verdict::Locked:   return "Locked";
            default:                return "Not checked";
        }
    }

    ImVec4 tint(const Verdict verdict)
    {
        switch (verdict)
        {
            case Verdict::Healthy:  return style::color_ok;
            case Verdict::Heavy:    return style::color_warning;
            case Verdict::Critical: return style::color_error;
            case Verdict::Treated:  return style::color_accent_1;
            default:                return style::color_text_faint;
        }
    }

    // people think in millimetres down here and in metres up there
    string length(const float metres)
    {
        char text[32];
        if (metres < 0.01f)
        {
            snprintf(text, sizeof(text), "%.2f mm", metres * 1000.0f);
        }
        else if (metres < 1.0f)
        {
            snprintf(text, sizeof(text), "%.0f cm", metres * 100.0f);
        }
        else
        {
            snprintf(text, sizeof(text), metres < 10.0f ? "%.1f m" : "%.0f m", metres);
        }
        return text;
    }

    string percent(const float share)
    {
        char text[16];
        snprintf(text, sizeof(text), "%.0f%%", share * 100.0f);
        return text;
    }

    string density(const float value)
    {
        char text[24];
        snprintf(text, sizeof(text), value < 10.0f ? "%.1fx" : "%.0fx", value);
        return text;
    }

    // blue where nothing moved, over green and yellow to red at the limit
    ImVec4 ramp(const float t)
    {
        const ImVec4 stops[5] = { ImVec4(0.10f, 0.22f, 0.62f, 1.0f), ImVec4(0.08f, 0.60f, 0.72f, 1.0f), ImVec4(0.30f, 0.75f, 0.30f, 1.0f), ImVec4(0.96f, 0.78f, 0.20f, 1.0f), ImVec4(0.90f, 0.16f, 0.12f, 1.0f) };
        const float position  = clamp(t, 0.0f, 1.0f) * 4.0f;
        const int index       = min(3, static_cast<int>(position));
        return style::lerp(stops[index], stops[index + 1], position - static_cast<float>(index));
    }

    shared_ptr<RHI_Texture> make_texture(const uint32_t size, const char* name, const function<ImVec4(uint32_t, uint32_t)>& color)
    {
        vector<RHI_Texture_Slice> slices(1);
        slices[0].mips.resize(1);
        vector<byte>& bytes = slices[0].mips[0].bytes;
        bytes.resize(static_cast<size_t>(size) * size * 4);
        for (uint32_t y = 0; y < size; y++)
        {
            for (uint32_t x = 0; x < size; x++)
            {
                const ImVec4 value  = color(x, y);
                const float list[4] = { value.x, value.y, value.z, value.w };
                for (uint32_t channel = 0; channel < 4; channel++)
                {
                    bytes[(static_cast<size_t>(y) * size + x) * 4 + channel] = static_cast<byte>(static_cast<uint8_t>(clamp(list[channel], 0.0f, 1.0f) * 255.0f + 0.5f));
                }
            }
        }
        return make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, size, size, 1, 1, RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv | RHI_Texture_Srgb, name, move(slices));
    }

    shared_ptr<Material> make_material(const char* name, const Color& color, RHI_Texture* texture)
    {
        shared_ptr<Material> material = make_shared<Material>();
        material->SetPersistent(false);
        material->SetObjectName(name);
        material->SetColor(color);
        material->SetProperty(MaterialProperty::Roughness, 0.62f);
        material->SetProperty(MaterialProperty::Metalness, 0.0f);
        material->SetProperty(MaterialProperty::TerrainBlend, 0.0f);
        material->SetProperty(MaterialProperty::TerrainCoating, 0.0f);
        // single sided models would show holes from behind
        material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
        if (texture)
        {
            material->SetTexture(MaterialTextureType::Color, texture);
        }
        return material;
    }

    // id and path of an asset in the world's own catalog, found by its id, its name or its path
    pair<string, string> find_in_catalog(const string& query)
    {
        string source;
        const string path = World::GetLibraryResourceDirectory() + "catalog.json";
        mcp_json::value root;
        string error;
        if (!FileSystem::Exists(path) || !FileSystem::ReadFile(path, source) || !mcp_json::parse(source, root, error))
        {
            return {};
        }
        const mcp_json::value* assets = root.find("assets");
        for (size_t i = 0; assets && i < assets->object_items.size(); i++)
        {
            const auto& [id, asset] = assets->object_items[i];
            const string file        = asset.member_string("path", "");
            if (id == query || file == query || asset.member_string("id", "") == query || asset.member_string("name", "") == query)
            {
                return { id, file };
            }
        }
        return {};
    }

    string extension_of(const string& path)
    {
        string extension = FileSystem::GetExtensionFromFilePath(path);
        transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
        return extension;
    }

    // text on a dark plate, readable over any preview
    void plate(ImDrawList* draw, const ImVec2& position, const string& title, const string& detail, const ImVec4& color)
    {
        const float pad      = scaled(8.0f);
        const ImVec2 first   = ImGui::CalcTextSize(title.c_str());
        const ImVec2 second  = detail.empty() ? ImVec2(0, 0) : ImGui::CalcTextSize(detail.c_str());
        const float width    = first.x + (detail.empty() ? 0.0f : second.x + pad) + pad * 2.0f;
        const ImVec2 max(position.x + width, position.y + first.y + pad);
        draw->AddRectFilled(position, max, IM_COL32(10, 13, 18, 200), scaled(5.0f));
        draw->AddText(ImVec2(position.x + pad, position.y + pad * 0.5f), ImGui::EditorUi::color(color), title.c_str());
        draw->AddText(ImVec2(position.x + pad * 2.0f + first.x, position.y + pad * 0.5f), IM_COL32(225, 230, 235, 235), detail.c_str());
    }

    // what changes, before on the left and after on the right
    void change_row(const char* name, const string& before, const string& after, const ImVec4& after_tint)
    {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextColored(style::color_text_muted, "%s", name);
        ImGui::TableSetColumnIndex(1);
        editor_ui::text_right(before.c_str(), style::color_text_muted);
        ImGui::TableSetColumnIndex(2);
        editor_ui::text_right(after.c_str(), after_tint);
    }

    void fact_row(const char* name, const string& value, const char* hint = nullptr, const ImVec4& value_tint = style::color_text)
    {
        ImGui::TextColored(style::color_text_muted, "%s", name);
        toolbar::tooltip(hint);
        ImGui::SameLine();
        editor_ui::text_right(value.c_str(), value_tint);
    }
}

using namespace mesh_doctor_ui;

//= SETUP ========================================================================================

MeshDoctor::MeshDoctor(Editor* editor) : Widget(editor)
{
    m_title         = "Mesh Doctor";
    m_visible       = false;
    m_toolbar_slot  = { ToolbarGroup::Rendering, 4 };
    m_toolbar_icon  = static_cast<int>(IconType::Model);
    m_backdrop      = Renderer_SecondaryViewBackdrop::Slate;
    m_next_request  = chrono::steady_clock::now();

    m_world_unloading_handle = SP_SUBSCRIBE_TO_EVENT(EventType::WorldUnloading, SP_EVENT_HANDLER(OnWorldUnloading));
}

MeshDoctor::~MeshDoctor()
{
    SP_UNSUBSCRIBE_FROM_EVENT(EventType::WorldUnloading, m_world_unloading_handle);
    WaitForJobs();
}

void MeshDoctor::WaitForJobs()
{
    // a file being written is finished, everything else is told to stop
    if (m_progress && m_task != Task::Optimizing && m_task != Task::Restoring)
    {
        m_progress->cancel = true;
    }
    if (m_treat_cancel)
    {
        *m_treat_cancel = true;
    }
    auto wait = [](auto& job)
    {
        if (job.valid())
        {
            job.wait();
        }
    };
    wait(m_scan_job);
    wait(m_texture_job);
    wait(m_write_job);
    wait(m_open_job);
    wait(m_treat_job);
    for (auto& job : m_retired)
    {
        wait(job);
    }
}

const char* MeshDoctor::task_name(const Task task)
{
    switch (task)
    {
        case Task::Counting:   return "counting";
        case Task::Checking:   return "checking";
        case Task::Textures:   return "textures";
        case Task::Optimizing: return "optimizing";
        case Task::Restoring:  return "restoring";
        default:               return "none";
    }
}

const char* MeshDoctor::show_name(const Show show)
{
    return show == Show::Compare ? "compare" : show == Show::Original ? "original" : "optimized";
}

const char* MeshDoctor::look_name(const Look look)
{
    return look == Look::Clay ? "clay" : look == Look::Wireframe ? "wireframe" : look == Look::Moved ? "shape_change" : "uv_grid";
}

void MeshDoctor::OnWorldUnloading()
{
    // the world takes the preview entities and the geometry on the graphics card with it
    Renderer::InvalidateSecondaryView();
    m_root_id = m_rig_id = m_camera_id = 0;
    m_part_ids[0] = m_part_ids[1] = 0;
    m_scene_path.clear();
    for (int i = 0; i < 2; i++)
    {
        m_meshes[i].reset();
    }
    for (shared_ptr<Material>& material : m_materials)
    {
        material.reset();
    }
    m_scene_material.reset();
    m_ramp.reset();
    m_checker.reset();
}

void MeshDoctor::SetPanelVisible(const bool visible)
{
    m_visible = visible;
    if (visible)
    {
        OnVisible();
    }
    else
    {
        OnInvisible();
    }
}

void MeshDoctor::OnVisible()
{
    if (!m_scanned && m_task == Task::None)
    {
        string error;
        Scan(error);
    }
    if (m_scanned)
    {
        CountUses();
    }
    m_dirty = true;
}

void MeshDoctor::OnInvisible()
{
    m_dragging = -1;
    // a capture that is on its way keeps its view
    if (!Renderer::IsSecondaryScreenshotPending())
    {
        Renderer::InvalidateSecondaryView();
    }
}

//= JOBS =========================================================================================

bool MeshDoctor::IsWorking() const
{
    return m_task != Task::None;
}

bool MeshDoctor::Scan(string& error)
{
    if (IsWorking())
    {
        error = string("already busy, ") + task_name(m_task);
        return false;
    }
    m_error.clear();
    m_message.clear();
    m_task     = Task::Counting;
    m_progress = make_shared<mesh_doctor::Progress>();
    m_scan_job = ThreadPool::RunDetached([progress = m_progress]() { return mesh_doctor::scan(*progress); });
    return true;
}

bool MeshDoctor::ScanTextures(string& error)
{
    if (IsWorking())
    {
        error = string("already busy, ") + task_name(m_task);
        return false;
    }
    m_task        = Task::Textures;
    m_progress    = make_shared<mesh_doctor::Progress>();
    m_texture_job = ThreadPool::RunDetached([progress = m_progress]() { return mesh_doctor::scan_textures(*progress); });
    return true;
}

void MeshDoctor::Stop()
{
    if (m_progress)
    {
        m_progress->cancel = true;
    }
}

const char* MeshDoctor::Blocker() const
{
    if (Engine::IsFlagSet(EngineMode::Playing))
    {
        return "Stop play mode first.";
    }
    if (World::IsSaving() || World::IsLoadingFromFile() || World::IsPreparing() || ProgressTracker::IsLoading())
    {
        return "Wait for loading or saving to finish.";
    }
    if (IsWorking())
    {
        return m_task == Task::Optimizing || m_task == Task::Restoring ? "Writing files..." : "Wait for the scan to finish, or stop it.";
    }
    return nullptr;
}

Entry* MeshDoctor::FindEntry(const string& path)
{
    const auto found = find_if(m_entries.begin(), m_entries.end(), [&](const Entry& entry) { return entry.path == path; });
    return found == m_entries.end() ? nullptr : &*found;
}

void MeshDoctor::CountUses()
{
    unordered_map<string, uint32_t> uses;
    for (Entity* entity : World::GetEntitiesWithRender())
    {
        Render* render = entity ? entity->GetComponent<Render>() : nullptr;
        Mesh* mesh     = render ? render->GetMesh() : nullptr;
        if (mesh && !entity->IsTransient())
        {
            uses[mesh->GetResourceFilePath()]++;
        }
    }
    for (Entry& entry : m_entries)
    {
        const auto found = uses.find(entry.path);
        entry.uses       = found == uses.end() ? 0 : found->second;
    }
}

void MeshDoctor::OnTick()
{
    // the display is not known yet when the widgets are made
    m_size_initial = Vector2(min(scaled(1480.0f), Display::GetWidth() * 0.9f), min(scaled(860.0f), Display::GetHeight() * 0.85f));
    m_size_min     = Vector2(min(scaled(1040.0f), Display::GetWidth() * 0.7f), min(scaled(560.0f), Display::GetHeight() * 0.6f));

    const auto ready = [](auto& job) { return job.valid() && job.wait_for(chrono::seconds(0)) == future_status::ready; };

    if (ready(m_scan_job))
    {
        const bool stopped = m_progress->cancel;
        const Task done    = m_task;
        m_task             = Task::None;
        try
        {
            vector<Entry> entries = m_scan_job.get();
            if (!stopped || done == Task::Checking)
            {
                m_entries = move(entries);
                m_scanned = true;
                m_checked = done == Task::Checking && !stopped;
                CountUses();
                UpdateRows();
            }
            if (done == Task::Counting && !stopped)
            {
                m_task     = Task::Checking;
                m_progress = make_shared<mesh_doctor::Progress>();
                m_scan_job = ThreadPool::RunDetached([progress = m_progress, list = m_entries]() mutable
                {
                    mesh_doctor::check(list, *progress);
                    return list;
                });
            }
        }
        catch (const exception& exception)
        {
            m_error = exception.what();
        }
    }

    if (ready(m_texture_job))
    {
        const bool stopped = m_progress->cancel;
        m_task             = Task::None;
        vector<TextureEntry> textures = m_texture_job.get();
        if (!stopped)
        {
            m_textures         = move(textures);
            m_textures_scanned = true;
            UpdateRows();
        }
    }

    if (ready(m_write_job))
    {
        m_task = Task::None;
        FinishWrite(m_write_job.get());
    }

    if (ready(m_open_job))
    {
        FinishOpen();
    }

    if (ready(m_treat_job))
    {
        m_treated = m_treat_job.get();
        if (m_treated && m_opened && m_scene_path.empty())
        {
            RefreshGeometry();
            BuildScene();
        }
    }
    erase_if(m_retired, [&](auto& job) { return ready(job); });
}

//= OPENING ======================================================================================

MeshDoctor::Shape MeshDoctor::build_shape(const Opened& opened, const mesh_doctor::Treatment* treatment)
{
    Shape shape;
    const bool native = extension_of(opened.model.path) == ".mesh";
    for (size_t index = 0; index < opened.model.parts.size(); index++)
    {
        const mesh_doctor::Part& part = opened.model.parts[index];
        const float* rows             = part.placement;
        const uint32_t base           = static_cast<uint32_t>(shape.vertices.size());
        const vector<uint32_t>& triangles = treatment ? treatment->parts[index].indices : part.indices;
        const size_t count            = treatment ? treatment->parts[index].vertex_source.size() : part.VertexCount();
        const float determinant       = rows[0] * (rows[5] * rows[10] - rows[6] * rows[9]) - rows[1] * (rows[4] * rows[10] - rows[6] * rows[8]) + rows[2] * (rows[4] * rows[9] - rows[5] * rows[8]);
        // gltf looks down the other z axis, mirrored so that text on a model is not
        const float side              = native ? 1.0f : -1.0f;
        const bool flip               = !native && determinant > 0.0f;

        auto rotate = [&](const float* v)
        {
            return Vector3(rows[0] * v[0] + rows[1] * v[1] + rows[2] * v[2], rows[4] * v[0] + rows[5] * v[1] + rows[6] * v[2], (rows[8] * v[0] + rows[9] * v[1] + rows[10] * v[2]) * side);
        };

        vector<Vector3> normals(count, Vector3::Zero);
        shape.vertices.reserve(shape.vertices.size() + count);
        for (size_t i = 0; i < count; i++)
        {
            const uint32_t source  = treatment ? treatment->parts[index].vertex_source[i] : static_cast<uint32_t>(i);
            const Vector3 position = rotate(&part.positions[source * size_t(3)]) + Vector3(rows[3], rows[7], rows[11] * side);
            RHI_Vertex_PosTexNorTan vertex;
            vertex.set_position((position - opened.center) / opened.radius);
            if (!part.uvs.empty())
            {
                vertex.set_uv(part.uvs[source * size_t(2)], part.uvs[source * size_t(2) + 1]);
            }
            if (!part.normals.empty())
            {
                normals[i] = rotate(&part.normals[source * size_t(3)]);
            }
            shape.vertices.push_back(vertex);
            shape.moved.push_back(0.0f);
        }
        for (size_t i = 0; i + 2 < triangles.size(); i += 3)
        {
            const uint32_t a = triangles[i], b = triangles[i + (flip ? 2 : 1)], c = triangles[i + (flip ? 1 : 2)];
            shape.indices.insert(shape.indices.end(), { base + a, base + b, base + c });
            if (part.normals.empty())
            {
                const Vector3 pa   = shape.vertices[base + a].get_position();
                const Vector3 face = Vector3::Cross(shape.vertices[base + b].get_position() - pa, shape.vertices[base + c].get_position() - pa);
                normals[a] = normals[a] + face;
                normals[b] = normals[b] + face;
                normals[c] = normals[c] + face;
            }
        }
        for (size_t i = 0; i < count; i++)
        {
            const Vector3 normal  = normals[i].LengthSquared() > 0.0f ? normals[i].Normalized() : Vector3::Up;
            const Vector3 across  = fabs(normal.y) < 0.9f ? Vector3::Up : Vector3::Right;
            shape.vertices[base + i].set_normal(normal);
            shape.vertices[base + i].set_tangent(Vector3::Cross(across, normal).Normalized());
        }
        if (treatment)
        {
            for (size_t i = 0; i < count; i++)
            {
                shape.moved[base + i] = treatment->parts[index].moved[treatment->parts[index].vertex_source[i]];
            }
        }
    }
    keep_spot(opened, shape);
    return shape;
}

// halves the view around the fullest place until something fills a fair part of it, the shape is at real size here
void MeshDoctor::find_spot(Opened& opened)
{
    constexpr float sparse = 0.01f; // surface against the square of the view, below this there is nothing to see
    constexpr float filled = 0.15f;

    const Shape& shape = opened.shape;
    vector<Vector3> centres;
    vector<float> areas;
    float total = 0.0f;
    for (size_t i = 0; i + 2 < shape.indices.size(); i += 3)
    {
        const Vector3 a = shape.vertices[shape.indices[i]].get_position();
        const Vector3 b = shape.vertices[shape.indices[i + 1]].get_position();
        const Vector3 c = shape.vertices[shape.indices[i + 2]].get_position();
        centres.push_back((a + b + c) / 3.0f);
        areas.push_back(Vector3::Cross(b - a, c - a).Length() * 0.5f);
        total += areas.back();
    }
    float reach = opened.radius;
    if (total >= reach * reach * sparse)
    {
        return;
    }

    Vector3 spot = opened.center;
    for (int step = 0; step < 16; step++)
    {
        constexpr int cells = 4;
        array<float, cells * cells * cells> weight = {};
        array<Vector3, cells * cells * cells> middle;
        middle.fill(Vector3::Zero);
        float inside = 0.0f;
        for (size_t i = 0; i < centres.size(); i++)
        {
            const Vector3 place = (centres[i] - spot) / reach;
            if (fabs(place.x) > 1.0f || fabs(place.y) > 1.0f || fabs(place.z) > 1.0f)
            {
                continue;
            }
            auto cell       = [](const float value) { return min(cells - 1, static_cast<int>((value + 1.0f) * 0.5f * cells)); };
            const int index = (cell(place.x) * cells + cell(place.y)) * cells + cell(place.z);
            weight[index]  += areas[i];
            middle[index]   = middle[index] + centres[i] * areas[i];
            inside         += areas[i];
        }
        const size_t best = max_element(weight.begin(), weight.end()) - weight.begin();
        if (inside >= reach * reach * filled || weight[best] <= 0.0f)
        {
            break;
        }
        spot   = middle[best] / weight[best];
        reach *= 0.5f;
    }
    opened.spot       = spot;
    opened.spot_reach = reach;
}

void MeshDoctor::keep_spot(const Opened& opened, Shape& shape)
{
    if (opened.spot_reach <= 0.0f)
    {
        return;
    }
    const Vector3 spot = (opened.spot - opened.center) / opened.radius;
    const float reach  = opened.spot_reach / opened.radius;
    vector<uint32_t> indices;
    vector<uint8_t> used(shape.vertices.size(), 0);
    for (size_t i = 0; i + 2 < shape.indices.size(); i += 3)
    {
        const uint32_t* corners = &shape.indices[i];
        const Vector3 place     = (shape.vertices[corners[0]].get_position() + shape.vertices[corners[1]].get_position() + shape.vertices[corners[2]].get_position()) / 3.0f - spot;
        if (fabs(place.x) <= reach && fabs(place.y) <= reach && fabs(place.z) <= reach)
        {
            indices.insert(indices.end(), corners, corners + 3);
            used[corners[0]] = used[corners[1]] = used[corners[2]] = 1;
        }
    }
    shape.indices = move(indices);
    // the vertices stay so that the numbering holds, but far away ones would stretch the bounds
    for (size_t i = 0; i < shape.vertices.size(); i++)
    {
        if (!used[i])
        {
            shape.vertices[i].set_position(Vector3::Zero);
        }
    }
}

shared_ptr<MeshDoctor::Opened> MeshDoctor::open_file(const string& path)
{
    shared_ptr<Opened> opened = make_shared<Opened>();
    if (!mesh_doctor::load(path, opened->model, opened->error))
    {
        return opened;
    }
    // at real size first, that gives the bounds, and then scaled to a sphere of radius one so that a bolt and a
    // mountain get the same light, the same shadows and the same camera
    opened->shape = build_shape(*opened, nullptr);
    if (opened->shape.indices.empty())
    {
        opened->error = "there is nothing to see in this file";
        return opened;
    }
    auto measure = [&]()
    {
        Vector3 low(FLT_MAX, FLT_MAX, FLT_MAX), high(-FLT_MAX, -FLT_MAX, -FLT_MAX);
        for (const uint32_t index : opened->shape.indices)
        {
            const Vector3 place = opened->shape.vertices[index].get_position();
            low  = Vector3(min(low.x, place.x), min(low.y, place.y), min(low.z, place.z));
            high = Vector3(max(high.x, place.x), max(high.y, place.y), max(high.z, place.z));
        }
        opened->center  = (low + high) * 0.5f;
        opened->radius  = max(1e-6f, (high - low).Length() * 0.5f);
        opened->extents = (high - low) * (0.5f / opened->radius);
    };
    measure();
    find_spot(*opened);
    if (opened->spot_reach > 0.0f)
    {
        // the shape is still at real size, so the spot is cut out with a scale of one
        opened->center = Vector3::Zero;
        opened->radius = 1.0f;
        keep_spot(*opened, opened->shape);
        measure();
    }
    opened->size    = opened->model.Size();
    for (RHI_Vertex_PosTexNorTan& vertex : opened->shape.vertices)
    {
        vertex.set_position((vertex.get_position() - opened->center) / opened->radius);
    }
    keep_spot(*opened, opened->shape);
    return opened;
}

void MeshDoctor::StartOpen(const string& path)
{
    if (m_open_job.valid())
    {
        m_open_next = path;
        return;
    }
    m_open_next.clear();
    m_open_path = path;
    m_open_job  = ThreadPool::RunDetached([path]()
    {
        try
        {
            return open_file(path);
        }
        catch (const exception& exception)
        {
            shared_ptr<Opened> failed = make_shared<Opened>();
            failed->error             = exception.what();
            return failed;
        }
    });
}

void MeshDoctor::StartTreat()
{
    if (m_treat_cancel)
    {
        *m_treat_cancel = true;
    }
    if (m_treat_job.valid())
    {
        m_retired.push_back(move(m_treat_job));
    }
    m_treated.reset();
    if (!m_opened || !m_opened->error.empty())
    {
        return;
    }
    m_treat_cancel        = make_shared<atomic<bool>>(false);
    const float tolerance = mesh_doctor::default_tolerance(m_opened->size) * m_strength;
    m_treat_job = ThreadPool::RunDetached([opened = m_opened, cancel = m_treat_cancel, tolerance]()
    {
        shared_ptr<Treated> treated = make_shared<Treated>();
        try
        {
            treated->treatment = mesh_doctor::treat(opened->model, tolerance, true, cancel.get());
            if (!*cancel)
            {
                treated->shape = build_shape(*opened, &treated->treatment);
            }
        }
        catch (const exception& exception)
        {
            SP_LOG_WARNING("Mesh Doctor: %s", exception.what());
            treated.reset();
        }
        return treated;
    });
}

void MeshDoctor::FinishOpen()
{
    shared_ptr<Opened> opened = m_open_job.get();
    if (!m_open_next.empty())
    {
        const string next = m_open_next;
        StartOpen(next);
        return;
    }
    m_opened = opened;
    m_error  = opened->error;
    StartTreat();
    RefreshGeometry();
    BuildScene();
}

bool MeshDoctor::Open(const string& query, string& error)
{
    string path = query;
    replace(path.begin(), path.end(), '\\', '/');
    if (query.empty())
    {
        error = "a path, asset id or name is required";
        return false;
    }
    const pair<string, string> asset = find_in_catalog(FileSystem::IsFile(path) ? path : query);
    if (!FileSystem::IsFile(path))
    {
        path = asset.second;
        if (path.empty() || !FileSystem::IsFile(path))
        {
            error = "no file and no catalog asset called " + query;
            return false;
        }
    }

    const string extension = extension_of(path);
    m_tab                  = 0;
    m_asset_id             = asset.first;
    m_error.clear();
    if (extension == ".mesh" || extension == ".gltf" || extension == ".glb")
    {
        if (path != m_current || !m_opened)
        {
            ResetView();
        }
        m_current  = path;
        m_selected = { path };
        m_reveal   = true;
        m_image.reset();
        DestroyScene();
        m_opened.reset();
        StartOpen(path);
        // whoever drives this from outside wants to look at it next, only the light version is allowed to take its time
        while (m_open_job.valid())
        {
            m_open_job.wait();
            FinishOpen();
        }
        if (m_opened && !m_opened->error.empty())
        {
            error = m_opened->error;
            return false;
        }
        return true;
    }

    DestroyScene();
    Entity* root = World::CreateEntity();
    root->SetObjectName("mesh_doctor_preview");
    root->SetTransient(true);
    if (extension == EXTENSION_PREFAB)
    {
        if (!Prefab::LoadFromFile(path, root))
        {
            World::RemoveEntityImmediate(root);
            error = "the prefab could not be loaded";
            return false;
        }
    }
    else if (extension == EXTENSION_MATERIAL)
    {
        m_scene_material = ResourceCache::Load<Material>(path);
        if (!m_scene_material)
        {
            World::RemoveEntityImmediate(root);
            error = "the material could not be loaded";
            return false;
        }
        Render* render = root->AddComponent<Render>();
        render->SetMesh(MeshType::Sphere);
        render->SetMaterial(m_scene_material);
    }
    else
    {
        World::RemoveEntityImmediate(root);
        error = "only meshes, models, prefabs and materials can be shown, look at a texture file directly";
        return false;
    }
    root->SetPosition(Vector3::Zero);
    m_root_id    = root->GetObjectId();
    m_root_owned = true;
    m_scene_path = path;
    m_current.clear();
    m_opened.reset();
    ResetView();
    BuildScene();
    return true;
}

bool MeshDoctor::OpenEntity(const uint64_t id, string& error)
{
    Entity* entity = World::GetEntityById(id);
    if (!entity)
    {
        error = "there is no entity with this id";
        return false;
    }
    DestroyScene();
    entity->SetTransient(true);
    if (!entity->GetParent())
    {
        entity->SetPosition(Vector3::Zero);
    }
    m_root_id    = id;
    m_root_owned = false;
    m_asset_id.clear();
    m_scene_path = "entity";
    m_current.clear();
    m_opened.reset();
    m_tab     = 0;
    m_visible = true;
    ResetView();
    BuildScene();
    return true;
}

//= WRITING ======================================================================================

bool MeshDoctor::StartWrite(const vector<string>& paths, const bool restore, string& error)
{
    if (const char* blocker = Blocker())
    {
        error = blocker;
        return false;
    }
    if (paths.empty())
    {
        error = "no mesh was named";
        return false;
    }
    m_error.clear();
    m_message.clear();
    m_task           = restore ? Task::Restoring : Task::Optimizing;
    m_progress       = make_shared<mesh_doctor::Progress>();
    m_progress->total = static_cast<uint32_t>(paths.size());
    m_write_job = ThreadPool::RunDetached([progress = m_progress, paths, restore, strength = m_strength]()
    {
        Written written;
        written.restored = restore;
        for (const string& path : paths)
        {
            if (progress->cancel)
            {
                break;
            }
            Entry entry;
            entry.path = path;
            string problem;
            try
            {
                mesh_doctor::Model model;
                if (restore)
                {
                    mesh_doctor::restore(path, problem);
                }
                else if (mesh_doctor::load(path, model, problem))
                {
                    const mesh_doctor::Treatment treatment = mesh_doctor::treat(model, mesh_doctor::default_tolerance(model.Size()) * strength, true);
                    if (!model.locked.empty())
                    {
                        problem = model.locked;
                    }
                    else if (none_of(treatment.parts.begin(), treatment.parts.end(), [](const mesh_doctor::TreatedPart& part) { return part.changed; }))
                    {
                        problem = "it is already as light as its shape allows";
                    }
                    else if (mesh_doctor::save(model, treatment, problem))
                    {
                        written.triangles_before += model.TriangleCount();
                        written.triangles_after  += treatment.triangles;
                    }
                }
                if (problem.empty())
                {
                    mesh_doctor::refresh(entry);
                    written.entries.push_back(entry);
                }
            }
            catch (const exception& exception)
            {
                problem = exception.what();
            }
            if (!problem.empty())
            {
                written.errors.push_back(path + ": " + problem);
            }
            progress->done++;
        }
        return written;
    });
    return true;
}

bool MeshDoctor::Apply(const vector<string>& paths, string& error)
{
    return StartWrite(paths, false, error);
}

bool MeshDoctor::Restore(const vector<string>& paths, string& error)
{
    return StartWrite(paths, true, error);
}

void MeshDoctor::FinishWrite(Written written)
{
    bool reload_world = false;
    for (Entry& entry : written.entries)
    {
        // meshes the world is drawing right now pick up the new file, an imported model only does so with the world
        if (shared_ptr<Mesh> mesh = ResourceCache::GetByPath<Mesh>(entry.path))
        {
            if (extension_of(entry.path) == ".mesh")
            {
                mesh->LoadFromFile(entry.path);
            }
            else
            {
                reload_world = true;
            }
        }
        if (Entry* existing = FindEntry(entry.path))
        {
            *existing = entry;
        }
    }
    CountUses();
    UpdateRows();

    if (!written.entries.empty())
    {
        const string count = to_string(written.entries.size()) + (written.entries.size() == 1 ? " mesh" : " meshes");
        m_message = written.restored
            ? "Restored " + count + "."
            : "Optimized " + count + ", " + format::compact(static_cast<double>(written.triangles_before)) + " triangles became " + format::compact(static_cast<double>(written.triangles_after)) + ".";
        if (reload_world)
        {
            m_message += " Reload the world to see it there.";
        }
    }
    if (!written.errors.empty())
    {
        m_error = written.errors.front();
        if (written.errors.size() > 1)
        {
            m_error += " (and " + to_string(written.errors.size() - 1) + " more)";
        }
        for (const string& problem : written.errors)
        {
            SP_LOG_WARNING("Mesh Doctor: %s", problem.c_str());
        }
    }
    if (m_opened && !m_current.empty())
    {
        StartOpen(m_current);
    }
}

//= PREVIEW ======================================================================================

void MeshDoctor::ResetView()
{
    m_yaw   = 0.65f;
    m_pitch = 0.35f;
    m_zoom  = 1.0f;
    m_pan   = Vector2::Zero;
    m_dirty = true;
}

bool MeshDoctor::ShowsBoth() const
{
    return m_show == Show::Compare && m_treated && m_scene_path.empty();
}

void MeshDoctor::DestroyScene()
{
    Renderer::InvalidateSecondaryView();
    if (Entity* rig = m_root_owned ? nullptr : World::GetEntityById(m_rig_id))
    {
        World::RemoveEntityImmediate(rig);
    }
    if (Entity* root = m_root_owned ? World::GetEntityById(m_root_id) : nullptr)
    {
        World::RemoveEntityImmediate(root);
    }
    m_root_id = m_rig_id = m_camera_id = 0;
    m_part_ids[0] = m_part_ids[1] = 0;
    m_root_owned = false;
    m_scene_path.clear();
    m_scene_material.reset();
}

// both meshes live in buffers of their own that are filled again for the next one, the big geometry buffer only ever
// grows, so a new mesh for everything you click on would use up memory without end
void MeshDoctor::RefreshGeometry()
{
    if (!m_opened || !m_opened->error.empty())
    {
        return;
    }
    const float limit = m_treated ? max(1e-9f, m_treated->treatment.tolerance) : 1.0f;
    for (int i = 0; i < 2; i++)
    {
        if (i == 1 && !m_treated)
        {
            continue;
        }
        const Shape& shape = i == 0 ? m_opened->shape : m_treated->shape;
        if (shape.indices.empty())
        {
            continue;
        }
        vector<RHI_Vertex_PosTexNorTan> vertices = shape.vertices;
        vector<uint32_t> indices                 = shape.indices;
        if (m_look == Look::Moved)
        {
            // the colour is looked up in a ramp, so the shape change rides on the texture coordinate
            size_t vertex = 0;
            for (size_t part = 0; m_treated && i == 0 && part < m_treated->treatment.parts.size(); part++)
            {
                for (const float moved : m_treated->treatment.parts[part].moved)
                {
                    vertices[vertex++].set_uv(clamp(moved / limit, 0.004f, 0.996f), 0.5f);
                }
            }
            for (; vertex < vertices.size(); vertex++)
            {
                vertices[vertex].set_uv(clamp(i == 1 ? shape.moved[vertex] / limit : 0.0f, 0.004f, 0.996f), 0.5f);
            }
        }
        if (m_meshes[i] && m_meshes[i]->UpdateGeometry(vertices, indices))
        {
            continue;
        }
        shared_ptr<Mesh> mesh = make_shared<Mesh>();
        mesh->SetObjectName(i == 0 ? "mesh_doctor_original" : "mesh_doctor_optimized");
        mesh->SetFlags(0);
        mesh->SetDynamic(true);
        mesh->AddGeometry(vertices, indices);
        mesh->CreateGpuBuffers();
        m_meshes[i] = mesh;
        if (Entity* part = World::GetEntityById(m_part_ids[i]))
        {
            // the old buffer goes away with this mesh, nothing may still point at it
            part->GetComponent<Render>()->SetMesh(mesh.get(), 0);
        }
    }
    m_dirty = true;
}

void MeshDoctor::ApplyLook()
{
    if (!m_materials[0])
    {
        m_ramp    = make_texture(256, "mesh_doctor_ramp", [](const uint32_t x, uint32_t) { return ramp(static_cast<float>(x) / 255.0f); });
        m_checker = make_texture(256, "mesh_doctor_grid", [](const uint32_t x, const uint32_t y)
        {
            const bool line = x % 32 == 0 || y % 32 == 0;
            const bool dark = ((x / 32) + (y / 32)) % 2 == 0;
            return line ? ImVec4(0.12f, 0.45f, 0.60f, 1.0f) : dark ? ImVec4(0.36f, 0.38f, 0.42f, 1.0f) : ImVec4(0.80f, 0.82f, 0.85f, 1.0f);
        });
        m_materials[0] = make_material("mesh_doctor_clay", Color(0.56f, 0.55f, 0.53f, 1.0f), nullptr);
        m_materials[1] = make_material("mesh_doctor_shape_change", Color(1.0f, 1.0f, 1.0f, 1.0f), m_ramp.get());
        m_materials[2] = make_material("mesh_doctor_uv_grid", Color(1.0f, 1.0f, 1.0f, 1.0f), m_checker.get());
    }
    const shared_ptr<Material>& material = m_materials[m_look == Look::Moved ? 1 : m_look == Look::Checker ? 2 : 0];
    for (const uint64_t id : m_part_ids)
    {
        if (Entity* part = World::GetEntityById(id))
        {
            part->GetComponent<Render>()->SetMaterial(material);
        }
    }
    m_dirty = true;
}

void MeshDoctor::BuildScene()
{
    const bool is_mesh = m_scene_path.empty();
    if (is_mesh)
    {
        DestroyScene();
        if (!m_opened || !m_opened->error.empty() || !m_meshes[0])
        {
            return;
        }
        Entity* root = World::CreateEntity();
        root->SetObjectName("mesh_doctor_preview");
        root->SetTransient(true);
        m_root_id    = root->GetObjectId();
        m_root_owned = true;
        // both are always there, the one that is not on show waits far below
        for (int i = 0; i < 2; i++)
        {
            if (i == 1 && (!m_treated || !m_meshes[1]))
            {
                continue;
            }
            Entity* part = World::CreateEntity();
            part->SetObjectName(i == 0 ? "original" : "optimized");
            part->SetTransient(true);
            part->SetParent(root);
            part->AddComponent<Render>()->SetMesh(m_meshes[i].get(), 0);
            m_part_ids[i] = part->GetObjectId();
        }
        m_scene_center = Vector3::Zero;
        m_scene_radius = 1.0f;
    }

    // a freshly created entity is only found by id after the world has taken it in
    World::ProcessPendingAdditions();
    Entity* root = World::GetEntityById(m_root_id);
    if (!root)
    {
        return;
    }
    root->SetActive(true);
    if (is_mesh)
    {
        ApplyLook();
        PlaceParts();
    }
    else
    {
        vector<Entity*> entities = { root };
        root->GetDescendants(&entities);
        preview_rig::compute_bounds(entities, m_scene_center, m_scene_radius);
    }
    const preview_rig::rig_ids ids = preview_rig::create(root, m_scene_center, m_scene_radius, "mesh_doctor");
    m_rig_id    = ids.rig;
    m_camera_id = ids.camera;
    World::ProcessPendingAdditions();
    UpdateCamera();
    root->SetActive(false);
    m_settle = 3;
    m_dirty  = true;
}

void MeshDoctor::PlaceParts()
{
    if (!m_scene_path.empty() || !m_opened)
    {
        return;
    }
    // side by side as the camera sees them, so they stay next to each other from every direction
    const Vector3 right(cos(m_yaw), 0.0f, sin(m_yaw));
    const float half    = fabs(right.x) * m_opened->extents.x + fabs(right.z) * m_opened->extents.z + pair_gap * 0.5f;
    const Vector3 away  = Vector3(0.0f, -1000.0f, 0.0f);
    const bool both     = ShowsBoth();
    const bool light    = m_show == Show::Light && m_treated;
    if (Entity* original = World::GetEntityById(m_part_ids[0]))
    {
        original->SetPositionLocal(both ? right * -half : light ? away : Vector3::Zero);
    }
    if (Entity* optimized = World::GetEntityById(m_part_ids[1]))
    {
        optimized->SetPositionLocal(both ? right * half : light ? Vector3::Zero : away);
    }
}

void MeshDoctor::UpdateCamera()
{
    Entity* entity = World::GetEntityById(m_camera_id);
    Camera* camera = entity ? entity->GetComponent<Camera>() : nullptr;
    if (!camera)
    {
        return;
    }
    float radius = m_scene_radius;
    if (m_scene_path.empty() && m_opened)
    {
        const Vector3& extents = m_opened->extents;
        const float width      = sqrt(extents.x * extents.x + extents.z * extents.z);
        radius                 = 0.9f;
        if (ShowsBoth())
        {
            radius = m_aspect >= 1.0f ? max(radius, (width * 2.0f + pair_gap) / m_aspect) : width * 2.0f + pair_gap;
        }
        PlaceParts();
    }
    // closer than the whole thing is done with the lens, the camera would run into the surface otherwise
    const Vector3 right(cos(m_yaw), 0.0f, sin(m_yaw));
    const Vector3 up(-sin(m_pitch) * sin(m_yaw), cos(m_pitch), sin(m_pitch) * cos(m_yaw));
    const Vector3 center = m_scene_center + (right * m_pan.x + up * m_pan.y) * m_scene_radius;
    camera->SetFovHorizontalDeg(fov_degrees);
    preview_rig::place_camera(entity, center, radius, m_yaw, m_pitch, min(m_zoom, 1.0f), m_aspect);
    m_frame_half = (entity->GetPosition() - center).Length() * min(m_zoom, 1.0f) * tan(fov_degrees * 0.5f * deg_to_rad) / max(m_aspect, 1.0f) / max(m_scene_radius, 1e-6f);
    if (m_zoom > 1.0f)
    {
        camera->SetFovHorizontalDeg(2.0f * atan(tan(fov_degrees * 0.5f * deg_to_rad) / m_zoom) * rad_to_deg);
    }
}

bool MeshDoctor::RequestRender(const uint32_t width, const uint32_t height)
{
    Entity* root   = World::GetEntityById(m_root_id);
    Entity* camera = World::GetEntityById(m_camera_id);
    if (!root || !camera)
    {
        return false;
    }
    m_aspect = static_cast<float>(width) / static_cast<float>(max(1u, height));
    UpdateCamera();
    const Renderer_SecondaryViewMode mode = m_look == Look::Wireframe ? Renderer_SecondaryViewMode::Wireframe : Renderer_SecondaryViewMode::Solid;
    if (!Renderer::RequestSecondaryView(camera, root, width, height, mode, m_backdrop))
    {
        return false;
    }
    m_dirty        = false;
    m_next_request = chrono::steady_clock::now() + chrono::milliseconds(16);
    return true;
}

void MeshDoctor::SetView(const optional<float> yaw, const optional<float> pitch, const optional<float> zoom, const optional<float> focus_x, const optional<float> focus_y)
{
    m_yaw   = yaw.value_or(m_yaw);
    m_pitch = clamp(pitch.value_or(m_pitch), -1.45f, 1.45f);
    m_zoom  = clamp(zoom.value_or(m_zoom), 0.3f, 40.0f);
    m_pan.x = focus_x ? *focus_x * m_frame_half : m_pan.x;
    m_pan.y = focus_y ? *focus_y * m_frame_half : m_pan.y;
    m_dirty = true;
}

void MeshDoctor::SetDisplay(const optional<Show> show, const optional<Look> look)
{
    m_show = show.value_or(m_show);
    if (look && *look != m_look)
    {
        const bool recolour = m_look == Look::Moved || *look == Look::Moved;
        m_look              = *look;
        if (recolour)
        {
            RefreshGeometry();
        }
        ApplyLook();
    }
    PlaceParts();
    m_dirty = true;
}

void MeshDoctor::SetStrength(const float strength)
{
    const float value = clamp(strength, 0.1f, 20.0f);
    if (value == m_strength && (m_treated || m_treat_job.valid()))
    {
        return;
    }
    m_strength = value;
    if (m_opened)
    {
        StartTreat();
        PlaceParts();
        m_dirty = true;
    }
}

bool MeshDoctor::Capture(const string& path, const uint32_t width, const uint32_t height, const Renderer_SecondaryViewBackdrop backdrop, string& error)
{
    if (!World::GetEntityById(m_root_id))
    {
        error = "open a mesh, prefab or entity first";
        return false;
    }
    if (Renderer::IsSecondaryScreenshotPending())
    {
        error = "another preview capture is still pending, try again in a moment";
        return false;
    }
    // whoever waits for the file must not read the previous capture
    FileSystem::CreateDirectory_(FileSystem::GetDirectoryFromFilePath(path));
    if (FileSystem::Exists(path))
    {
        FileSystem::Delete(path);
        if (FileSystem::Exists(path))
        {
            error = "the previous capture at this path is still being written";
            return false;
        }
    }
    // the renderer takes requests on its own thread, a capture can only be met by a render at or after the one it was
    // registered against, so one more is queued behind it, without that a closed window would wait forever
    const Renderer_SecondaryViewBackdrop shown = m_backdrop;
    m_backdrop    = backdrop;
    const bool ok = RequestRender(width, height) && Renderer::ScreenshotSecondary(path) && RequestRender(width, height);
    m_backdrop    = shown;
    m_dirty       = true;
    if (!ok)
    {
        error = "the preview could not be rendered";
    }
    return ok;
}

MeshDoctor::Status MeshDoctor::GetStatus() const
{
    Status status;
    status.loaded_path = m_scene_path.empty() ? (m_opened ? m_current : "") : (m_root_owned ? m_scene_path : "");
    status.previewed_entity = m_scene_path == "entity" ? m_root_id : 0;
    status.asset_id   = m_asset_id;
    status.message    = m_message;
    status.last_error = m_error;
    if (m_scene_path.empty() && m_opened)
    {
        status.vertices  = m_opened->model.VertexCount();
        status.triangles = m_opened->model.TriangleCount();
        status.tolerance = mesh_doctor::default_tolerance(m_opened->size) * m_strength;
        if (m_treated)
        {
            status.light_vertices  = m_treated->treatment.vertices;
            status.light_triangles = m_treated->treatment.triangles;
            status.moved_max       = m_treated->treatment.moved_max;
            status.bend_degrees    = m_treated->treatment.bend_degrees;
        }
    }
    else if (Entity* root = World::GetEntityById(m_root_id))
    {
        vector<Entity*> entities = { root };
        root->GetDescendants(&entities);
        for (Entity* entity : entities)
        {
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            if (render && render->GetMesh())
            {
                status.vertices  += render->GetVertexCount();
                status.triangles += render->GetIndexCount() / 3;
            }
        }
    }
    status.strength = m_strength;
    status.opening  = m_open_job.valid();
    status.treating = m_treat_job.valid();
    status.task     = m_task;
    status.done     = m_progress ? m_progress->done.load() : 0;
    status.total    = m_progress ? m_progress->total.load() : 0;
    status.scanned  = m_scanned;
    status.checked  = m_checked;
    status.yaw      = m_yaw;
    status.pitch    = m_pitch;
    status.zoom     = m_zoom;
    status.show     = m_show;
    status.look     = m_look;
    return status;
}

//= WINDOW =======================================================================================

void MeshDoctor::UpdateRows()
{
    m_rows.clear();
    for (size_t i = 0; i < m_entries.size(); i++)
    {
        if ((!m_filter || *m_filter == m_entries[i].GetVerdict()) && m_search.PassFilter(m_entries[i].path.c_str()))
        {
            m_rows.push_back(i);
        }
    }
    auto value = [&](const Entry& e) -> double
    {
        switch (m_sort_column)
        {
            case 1:  return e.size;
            case 2:  return static_cast<double>(e.triangles);
            case 3:  return e.density;
            // until everything is checked the ones that look too dense for their size come first
            default: return e.checked || e.treated || !e.locked.empty() ? static_cast<double>(e.SavedTriangles()) : static_cast<double>(e.triangles) * (1.0 - 1.0 / max(1.0, static_cast<double>(e.density)));
        }
    };
    stable_sort(m_rows.begin(), m_rows.end(), [&](const size_t left, const size_t right)
    {
        const Entry& a = m_entries[m_sort_ascending ? left : right];
        const Entry& b = m_entries[m_sort_ascending ? right : left];
        return m_sort_column == 0 ? a.name < b.name : value(a) < value(b);
    });
    m_texture_rows.clear();
    for (size_t i = 0; i < m_textures.size(); i++)
    {
        if (m_search.PassFilter(m_textures[i].path.c_str()))
        {
            m_texture_rows.push_back(i);
        }
    }
    // the ones with something to say first, the list is by size already
    stable_partition(m_texture_rows.begin(), m_texture_rows.end(), [&](const size_t i) { return m_textures[i].oversized || !m_textures[i].duplicate_of.empty(); });
}

void MeshDoctor::DrawToolbar()
{
    const float gap = scaled(5.0f);
    if (editor_ui::segmented_control("##tabs", { "Meshes", "Textures" }, &m_tab, scaled(190.0f)) && m_tab == 1 && !m_textures_scanned)
    {
        string error;
        ScanTextures(error);
    }
    ImGui::SameLine(0, scaled(12.0f));
    const string count = to_string(m_tab == 0 ? m_rows.size() : m_texture_rows.size());
    if (toolbar::search("##search", "Search", m_search, scaled(240.0f), count.c_str(), m_tab == 0 ? m_rows.empty() : m_texture_rows.empty()))
    {
        UpdateRows();
    }

    if (m_tab == 0 && m_scanned)
    {
        ImGui::SameLine(0, scaled(12.0f));
        unordered_map<int, size_t> counts;
        for (const Entry& entry : m_entries)
        {
            counts[static_cast<int>(entry.GetVerdict())]++;
        }
        auto filter = [&](const optional<Verdict> verdict, const char* hint)
        {
            const size_t amount = verdict ? counts[static_cast<int>(*verdict)] : m_entries.size();
            if (verdict && amount == 0 && m_filter != verdict)
            {
                return;
            }
            const string text = string(verdict ? label(*verdict) : "All") + " " + to_string(amount) + "###filter" + to_string(verdict ? static_cast<int>(*verdict) : -1);
            const bool active = m_filter == verdict;
            if (toolbar::pill(text.c_str(), active, verdict ? tint(*verdict) : style::color_accent_1, hint, verdict.has_value()))
            {
                m_filter = active ? nullopt : verdict;
                UpdateRows();
            }
            ImGui::SameLine(0, gap);
        };
        filter(nullopt, "Every mesh and model in the game");
        filter(Verdict::Critical, "Half of the triangles or more can go, and it is a lot of them");
        filter(Verdict::Heavy, "A quarter of the triangles or more can go");
        filter(Verdict::Healthy, "Already about as light as its shape allows");
        filter(Verdict::Unchecked, "Counted, how much can go is not known yet");
        filter(Verdict::Treated, "Made lighter with this tool, the original is kept");
        filter(Verdict::Locked, "Has to stay as it is, select one to see why");
        ImGui::NewLine();
        ImGui::SameLine();
    }

    if (IsWorking())
    {
        const float width     = scaled(230.0f);
        const float stop      = toolbar::ghost_button_width("Stop");
        toolbar::align_right(width + stop + gap);
        const uint32_t done   = m_progress->done;
        const uint32_t total  = max(1u, m_progress->total.load());
        const char* verb      = m_task == Task::Counting ? "Counting" : m_task == Task::Checking ? "Checking" : m_task == Task::Textures ? "Reading textures" : m_task == Task::Optimizing ? "Optimizing" : "Restoring";
        const string text     = string(verb) + " " + to_string(done) + " / " + to_string(total);
        const ImVec2 min      = ImGui::GetCursorScreenPos();
        const ImVec2 max(min.x + width, min.y + ImGui::GetFrameHeight());
        const float rounding  = ImGui::GetFrameHeight() * 0.5f;
        ImDrawList* draw      = ImGui::GetWindowDrawList();
        draw->AddRectFilled(min, max, ImGui::EditorUi::color(style::color_canvas_deep), rounding);
        draw->AddRectFilled(min, ImVec2(min.x + std::max(rounding * 2.0f, width * static_cast<float>(done) / static_cast<float>(total)), max.y), ImGui::EditorUi::color(ImGui::EditorUi::alpha(style::color_accent_1, 0.25f)), rounding);
        draw->AddRect(min, max, ImGui::EditorUi::color(style::color_border), rounding);
        const ImVec2 size     = ImGui::CalcTextSize(text.c_str());
        draw->AddText(ImVec2((min.x + max.x - size.x) * 0.5f, (min.y + max.y - size.y) * 0.5f), ImGui::EditorUi::color(style::color_text), text.c_str());
        ImGui::Dummy(ImVec2(width, ImGui::GetFrameHeight()));
        ImGui::SameLine(0, gap);
        if (toolbar::ghost_button("Stop", "Finish the file in hand and stop there"))
        {
            Stop();
        }
    }
    else
    {
        const char* text = "Scan again";
        toolbar::align_right(toolbar::ghost_button_width(text));
        if (toolbar::ghost_button(text, "Look at every file again, only new and changed ones take time"))
        {
            string error;
            m_tab == 0 ? Scan(error) : ScanTextures(error);
        }
    }
}

void MeshDoctor::DrawSummary()
{
    if (m_tab == 1)
    {
        uint64_t bytes = 0, duplicate_bytes = 0;
        size_t oversized = 0, duplicates = 0;
        for (const TextureEntry& texture : m_textures)
        {
            bytes           += texture.bytes;
            oversized       += texture.oversized ? 1 : 0;
            duplicates      += texture.duplicate_of.empty() ? 0 : 1;
            duplicate_bytes += texture.duplicate_of.empty() ? 0 : texture.bytes;
        }
        editor_ui::stat_strip("##summary",
        {
            { format::grouped(static_cast<double>(m_textures.size())), "Textures" },
            { format::bytes(static_cast<double>(bytes)), "On disk" },
            { format::grouped(static_cast<double>(oversized)), "Larger than 4k", oversized ? style::color_warning : style::color_ok },
            { format::grouped(static_cast<double>(duplicates)), "Exact copies", duplicates ? style::color_warning : style::color_ok },
            { format::bytes(static_cast<double>(duplicate_bytes)), "In copies" }
        });
        return;
    }
    uint64_t triangles = 0, saved = 0, removed = 0;
    size_t problems = 0, treated = 0;
    for (const Entry& entry : m_entries)
    {
        const Verdict verdict = entry.GetVerdict();
        triangles += entry.triangles;
        saved     += entry.SavedTriangles();
        problems  += verdict == Verdict::Critical || verdict == Verdict::Heavy ? 1 : 0;
        treated   += entry.treated ? 1 : 0;
        removed   += entry.treated && entry.original_triangles > entry.triangles ? entry.original_triangles - entry.triangles : 0;
    }
    const float share = triangles ? static_cast<float>(saved) / static_cast<float>(triangles) : 0.0f;
    editor_ui::stat_strip("##summary",
    {
        { format::grouped(static_cast<double>(m_entries.size())), "Meshes" },
        { format::compact(static_cast<double>(triangles)), "Triangles" },
        { m_checked ? format::compact(static_cast<double>(saved)) + "  (" + percent(share) + ")" : "...", "Can go", style::color_warning },
        { m_checked ? format::grouped(static_cast<double>(problems)) : "...", "Need attention", problems ? style::color_error : style::color_ok },
        { format::grouped(static_cast<double>(treated)), "Optimized", style::color_accent_1 },
        { format::compact(static_cast<double>(removed)), "Removed so far", style::color_accent_1 }
    });
}

void MeshDoctor::DrawMeshes(const float width, const float height)
{
    ImGui::BeginChild("##meshes", ImVec2(width, height));
    if (!m_scanned)
    {
        string error;
        if (IsWorking())
        {
            editor_ui::empty_state("Looking at every mesh in the game", "The first time takes longest. After that only new and changed files are read.");
        }
        else if (editor_ui::empty_state("Nothing scanned yet", "Mesh Doctor finds the meshes that carry more triangles than their size needs.", "Scan the game"))
        {
            Scan(error);
        }
        ImGui::EndChild();
        return;
    }
    if (m_rows.empty())
    {
        if (editor_ui::empty_state("Nothing here", "No mesh matches this search and filter.", "Show all"))
        {
            m_filter.reset();
            m_search.Clear();
            UpdateRows();
        }
        ImGui::EndChild();
        return;
    }

    uint64_t most = 1;
    for (const size_t index : m_rows)
    {
        most = max(most, m_entries[index].triangles);
    }

    string open;
    ImGui::EditorUi::push_table_style();
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_BordersInnerV;
    if (ImGui::BeginTable("##table", 5, flags, ImVec2(-1, -1)))
    {
        constexpr ImGuiTableColumnFlags number = ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending;
        ImGui::TableSetupColumn("Mesh", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Size", number, scaled(58.0f));
        ImGui::TableSetupColumn("Triangles", number, scaled(82.0f));
        ImGui::TableSetupColumn("Density", number, scaled(62.0f));
        ImGui::TableSetupColumn("Can go", number | ImGuiTableColumnFlags_DefaultSort, scaled(66.0f));
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        if (ImGuiTableSortSpecs* sort = ImGui::TableGetSortSpecs(); sort && sort->SpecsDirty && sort->SpecsCount > 0)
        {
            m_sort_column    = sort->Specs[0].ColumnIndex;
            m_sort_ascending = sort->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            sort->SpecsDirty = false;
            UpdateRows();
        }

        // walk the list with the arrow keys, each one opens as you get to it
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput)
        {
            const int step = (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : 0) - (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? 1 : 0);
            if (step != 0)
            {
                int row = 0;
                for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
                {
                    row = m_entries[m_rows[i]].path == m_current ? clamp(i + step, 0, static_cast<int>(m_rows.size()) - 1) : row;
                }
                open     = m_entries[m_rows[row]].path;
                m_anchor = row;
                m_reveal = true;
            }
        }

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_rows.size()));
        if (m_reveal)
        {
            const string& target = open.empty() ? m_current : open;
            for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
            {
                if (m_entries[m_rows[i]].path == target)
                {
                    clipper.IncludeItemByIndex(i);
                }
            }
        }
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; row++)
            {
                const Entry& entry    = m_entries[m_rows[row]];
                const Verdict verdict = entry.GetVerdict();
                ImGui::PushID(row);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);

                const float radius  = scaled(3.0f);
                const ImVec2 cursor = ImGui::GetCursorScreenPos();
                const bool selected = m_selected.contains(entry.path);
                if (ImGui::Selectable("##row", selected, ImGuiSelectableFlags_SpanAllColumns))
                {
                    const ImGuiIO& io = ImGui::GetIO();
                    if (io.KeyShift && m_anchor >= 0 && m_anchor < static_cast<int>(m_rows.size()))
                    {
                        m_selected.clear();
                        for (int i = min(m_anchor, row); i <= max(m_anchor, row); i++)
                        {
                            m_selected.insert(m_entries[m_rows[i]].path);
                        }
                    }
                    else if (io.KeyCtrl)
                    {
                        if (!m_selected.erase(entry.path))
                        {
                            m_selected.insert(entry.path);
                        }
                        m_anchor = row;
                    }
                    else
                    {
                        open     = entry.path;
                        m_anchor = row;
                    }
                }
                toolbar::tooltip(entry.path.c_str());
                if (m_reveal && entry.path == (open.empty() ? m_current : open))
                {
                    ImGui::SetScrollHereY(0.5f);
                    m_reveal = false;
                }
                ImDrawList* draw = ImGui::GetWindowDrawList();
                ImGui::EditorUi::status_dot(draw, ImVec2(cursor.x + radius * 2.0f, cursor.y + ImGui::GetTextLineHeight() * 0.5f), radius, tint(verdict));
                const float text_x = cursor.x + radius * 4.0f + scaled(6.0f);
                draw->AddText(ImVec2(text_x, cursor.y), ImGui::EditorUi::color(style::color_text), entry.name.c_str());
                draw->AddText(ImVec2(text_x + ImGui::CalcTextSize(entry.name.c_str()).x + scaled(10.0f), cursor.y), ImGui::EditorUi::color(style::color_text_faint), entry.folder.c_str());

                ImGui::TableSetColumnIndex(1);
                editor_ui::text_right(length(entry.size).c_str(), style::color_text_muted);
                ImGui::TableSetColumnIndex(2);
                editor_ui::cell_bar(format::compact(static_cast<double>(entry.triangles)).c_str(), sqrt(static_cast<float>(entry.triangles) / static_cast<float>(most)), style::color_accent_1);
                ImGui::TableSetColumnIndex(3);
                editor_ui::text_right(density(entry.density).c_str(), entry.density > 4.0f ? style::color_warning : style::color_text_muted);
                ImGui::TableSetColumnIndex(4);
                if (entry.treated)
                {
                    editor_ui::text_right("done", style::color_accent_1);
                }
                else if (!entry.locked.empty() || !entry.checked)
                {
                    editor_ui::text_right(entry.locked.empty() ? "..." : "-", style::color_text_faint);
                }
                else
                {
                    editor_ui::cell_bar(percent(entry.SavedShare()).c_str(), entry.SavedShare(), tint(verdict));
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::EditorUi::pop_table_style();
    ImGui::EndChild();

    if (!open.empty())
    {
        m_selected = { open };
        if (open != m_current || !m_opened)
        {
            ResetView();
            m_current  = open;
            m_asset_id = find_in_catalog(open).first;
            m_error.clear();
            m_message.clear();
            StartOpen(open);
        }
    }
}

void MeshDoctor::DrawPreview(const float width, const float height)
{
    ImGui::BeginChild("##preview", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const ImVec2 size(max(1.0f, ImGui::GetContentRegionAvail().x), max(1.0f, ImGui::GetContentRegionAvail().y));
    const uint32_t pixel_width  = static_cast<uint32_t>(size.x);
    const uint32_t pixel_height = static_cast<uint32_t>(size.y);
    RHI_Texture* output         = Renderer::GetSecondaryViewOutput();
    const bool has_scene        = World::GetEntityById(m_root_id) != nullptr;
    const bool ready            = has_scene && output && Renderer::IsSecondaryViewReady();

    if (!has_scene && m_opened && m_opened->error.empty() && !World::IsLoadingFromFile())
    {
        // the world was swapped underneath
        RefreshGeometry();
        BuildScene();
    }
    if (ready && m_settle > 0)
    {
        m_settle--;
        m_dirty = true;
    }
    if (has_scene && (!Renderer::IsSecondaryViewReady() || (output && (output->GetWidth() != pixel_width || output->GetHeight() != pixel_height))))
    {
        m_dirty = true;
    }

    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 max(min.x + size.x, min.y + size.y);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (ready)
    {
        ImGuiSp::image(output, size);
    }
    else
    {
        draw->AddRectFilled(min, max, ImGui::EditorUi::color(style::color_canvas_deep), scaled(6.0f));
    }

    ImGui::SetCursorScreenPos(min);
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##canvas", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const ImGuiIO& io  = ImGui::GetIO();
    const bool hovered = ImGui::IsItemHovered();
    for (int button = 0; button < 3; button++)
    {
        if (hovered && ImGui::IsMouseClicked(button))
        {
            m_dragging = button;
        }
    }
    if (m_dragging >= 0 && !ImGui::IsMouseDown(m_dragging))
    {
        m_dragging = -1;
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {
        ResetView();
        m_dragging = -1;
    }
    if (m_dragging >= 0 && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f))
    {
        if (m_dragging == ImGuiMouseButton_Left)
        {
            const float speed = 0.012f / std::max(1.0f, sqrt(m_zoom));
            m_yaw            -= io.MouseDelta.x * speed;
            m_pitch           = clamp(m_pitch + io.MouseDelta.y * speed, -1.45f, 1.45f);
        }
        else
        {
            const float speed = m_frame_half * 2.0f / (std::min(size.x, size.y) * m_zoom);
            m_pan.x          -= io.MouseDelta.x * speed;
            m_pan.y          += io.MouseDelta.y * speed;
        }
        m_dirty = true;
    }
    if (hovered && io.MouseWheel != 0.0f)
    {
        // towards the pointer, so what you look at stays under it
        const float before = m_zoom;
        m_zoom             = clamp(m_zoom * (io.MouseWheel > 0.0f ? 1.2f : 1.0f / 1.2f), 0.3f, 40.0f);
        const float shift  = m_frame_half * 2.0f / std::min(size.x, size.y) * (1.0f / before - 1.0f / m_zoom);
        m_pan.x           += (io.MousePos.x - (min.x + max.x) * 0.5f) * shift;
        m_pan.y           -= (io.MousePos.y - (min.y + max.y) * 0.5f) * shift;
        m_dirty = true;
    }

    const float inset = scaled(10.0f);
    if (!ready)
    {
        const bool opening  = m_open_job.valid() || has_scene;
        const string title  = opening ? "Opening..." : m_error.empty() ? "Pick a mesh from the list" : "This one cannot be opened";
        const ImVec2 extent = ImGui::CalcTextSize(title.c_str());
        draw->AddText(ImVec2((min.x + max.x - extent.x) * 0.5f, (min.y + max.y - extent.y) * 0.5f), ImGui::EditorUi::color(style::color_text_muted), title.c_str());
    }
    else if (m_scene_path.empty() && m_opened)
    {
        const string before = format::grouped(static_cast<double>(m_opened->model.TriangleCount())) + " triangles";
        const string after  = m_treated ? format::grouped(static_cast<double>(m_treated->treatment.triangles)) + " triangles" : "";
        const float top     = min.y + inset * 2.0f + ImGui::GetFrameHeight();
        const bool light    = m_show == Show::Light && m_treated;
        if (!light)
        {
            plate(draw, ImVec2(min.x + inset, top), "Original", before, style::color_warning);
        }
        if (m_treated && m_show != Show::Original)
        {
            plate(draw, ImVec2((light ? min.x : (min.x + max.x) * 0.5f) + inset, top), "Optimized", after, style::color_ok);
        }
        else if (m_treat_job.valid())
        {
            plate(draw, ImVec2((min.x + max.x) * 0.5f + inset, top), "Working out the light version...", "", style::color_accent_hi);
        }
        if (m_opened->spot_reach > 0.0f)
        {
            plate(draw, ImVec2(min.x + inset, top + ImGui::GetTextLineHeight() + scaled(14.0f)), "Close-up", "the whole file is " + length(m_opened->size) + " across", style::color_accent_hi);
        }

        ImGui::SetCursorScreenPos(ImVec2(min.x + inset, min.y + inset));
        uint32_t show = static_cast<uint32_t>(m_show);
        if (editor_ui::segmented_control("##show", { "Compare", "Original", "Optimized" }, &show, scaled(270.0f)))
        {
            SetDisplay(static_cast<Show>(show), nullopt);
        }
        const float look_width = scaled(360.0f);
        const bool narrow      = size.x < look_width + scaled(270.0f) + inset * 3.0f;
        ImGui::SetCursorScreenPos(ImVec2(max.x - look_width - inset, narrow ? max.y - inset - ImGui::GetFrameHeight() - scaled(6.0f) : min.y + inset));
        uint32_t look = static_cast<uint32_t>(m_look);
        if (editor_ui::segmented_control("##look", { "Clay", "Wireframe", "Shape change", "UV grid" }, &look, look_width))
        {
            SetDisplay(nullopt, static_cast<Look>(look));
        }

        // what the colours stand for
        if (m_look == Look::Moved && m_treated)
        {
            const float bar_width  = scaled(180.0f);
            const float bar_height = scaled(8.0f);
            const ImVec2 corner(min.x + inset, max.y - inset - bar_height - ImGui::GetTextLineHeight() - scaled(14.0f));
            draw->AddRectFilled(corner, ImVec2(corner.x + bar_width + scaled(20.0f), max.y - inset), IM_COL32(10, 13, 18, 200), scaled(5.0f));
            const ImVec2 bar(corner.x + scaled(10.0f), corner.y + scaled(8.0f));
            for (int i = 0; i < 24; i++)
            {
                const float x = bar.x + bar_width * static_cast<float>(i) / 24.0f;
                draw->AddRectFilled(ImVec2(x, bar.y), ImVec2(x + bar_width / 24.0f + 1.0f, bar.y + bar_height), ImGui::EditorUi::color(ramp((static_cast<float>(i) + 0.5f) / 24.0f)));
            }
            const string limit = length(m_treated->treatment.tolerance);
            const float text_y = bar.y + bar_height + scaled(3.0f);
            draw->AddText(ImVec2(bar.x, text_y), IM_COL32(225, 230, 235, 235), "did not move");
            draw->AddText(ImVec2(bar.x + bar_width - ImGui::CalcTextSize(limit.c_str()).x, text_y), IM_COL32(225, 230, 235, 235), limit.c_str());
        }
    }
    else
    {
        const Status status = GetStatus();
        plate(draw, ImVec2(min.x + inset, min.y + inset), m_scene_path == "entity" ? "Entity" : FileSystem::GetFileNameFromFilePath(m_scene_path), format::grouped(static_cast<double>(status.triangles)) + " triangles", style::color_accent_hi);
    }

    if (m_dirty && has_scene && !Renderer::IsSecondaryScreenshotPending() && chrono::steady_clock::now() >= m_next_request)
    {
        RequestRender(pixel_width, pixel_height);
    }
    ImGui::EndChild();
}

void MeshDoctor::DrawInspector(const float width, const float height)
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(12.0f), scaled(10.0f)));
    ImGui::BeginChild("##inspector", ImVec2(width, height), ImGuiChildFlags_Borders);
    ImGui::PopStyleVar();
    const Entry* entry = FindEntry(m_current);
    if (!entry)
    {
        editor_ui::empty_state("No mesh selected", "The list starts with the ones that waste the most. Arrow keys walk through it.");
        ImGui::EndChild();
        return;
    }

    const Verdict verdict = entry->GetVerdict();
    ImGui::PushFont(Editor::font_bold, 0.0f);
    ImGui::TextWrapped("%s", entry->name.c_str());
    ImGui::PopFont();
    ImGui::TextColored(style::color_text_faint, "%s", entry->folder.c_str());
    ImGui::Dummy(ImVec2(0, scaled(2.0f)));
    editor_ui::chip(label(verdict), tint(verdict));
    ImGui::Dummy(ImVec2(0, scaled(4.0f)));

    // one sentence that says what is wrong
    char reason[256];
    if (!entry->locked.empty())
    {
        snprintf(reason, sizeof(reason), "%s.", entry->locked.c_str());
    }
    else if (entry->density >= 1.5f)
    {
        snprintf(reason, sizeof(reason), "About %.0f times more triangles than something %s big needs.", entry->density, length(entry->size).c_str());
    }
    else
    {
        snprintf(reason, sizeof(reason), "The triangle count fits something %s big.", length(entry->size).c_str());
    }
    editor_ui::layout::note(reason, tint(verdict));

    const uint64_t before = entry->treated ? entry->original_triangles : entry->triangles;
    if (m_opened && m_opened->error.empty() && entry->locked.empty())
    {
        editor_ui::layout::section_header("Before and after");
        const bool known             = m_treated != nullptr;
        const uint64_t vertices      = m_opened->model.VertexCount();
        const float kept             = known && before ? static_cast<float>(m_treated->treatment.triangles) / static_cast<float>(before) : 1.0f;
        if (ImGui::BeginTable("##change", 3))
        {
            change_row("Triangles", format::grouped(static_cast<double>(m_opened->model.TriangleCount())), known ? format::grouped(static_cast<double>(m_treated->treatment.triangles)) : "...", style::color_ok);
            change_row("Vertices", format::grouped(static_cast<double>(vertices)), known ? format::grouped(static_cast<double>(m_treated->treatment.vertices)) : "...", style::color_ok);
            ImGui::EndTable();
        }
        ImGui::Dummy(ImVec2(0, scaled(2.0f)));
        editor_ui::stacked_bar("##kept",
        {
            { "Stays", kept, style::color_ok, percent(kept) },
            { "Goes",  1.0f - kept, ImGui::EditorUi::alpha(style::color_error, 0.55f), percent(1.0f - kept) }
        }, 1.0, scaled(10.0f));
        ImGui::Dummy(ImVec2(0, scaled(4.0f)));

        fact_row("Triangles that go", known ? percent(1.0f - kept) : "...", nullptr, style::color_ok);
        fact_row("Most the shape moved", known ? length(m_treated->treatment.moved_max) : "...", "Measured between the two surfaces, in both directions, not estimated.");
        char bend[32];
        snprintf(bend, sizeof(bend), "%.1f degrees", known ? m_treated->treatment.bend_degrees : 0.0f);
        fact_row("Most the shading turned", known ? bend : "...", "How far the light on the surface can shift. 99 of 100 places turn less than this.");

        editor_ui::layout::section_header("How far it may go");
        uint32_t level         = m_strength <= 0.5f ? 0 : m_strength <= 1.0f ? 1 : m_strength <= 2.0f ? 2 : 3;
        const float levels[4]  = { 0.5f, 1.0f, 2.0f, 4.0f };
        if (editor_ui::segmented_control("##strength", { "Gentle", "Normal", "Strong", "Max" }, &level))
        {
            SetStrength(levels[level]);
        }
        const string limit = "No point of the surface moves further than " + length(mesh_doctor::default_tolerance(m_opened->size) * m_strength) + ". Small parts get a tighter limit.";
        editor_ui::layout::caption(limit.c_str());
    }

    editor_ui::layout::section_header("About this file");
    fact_row("Size", length(entry->size));
    fact_row("Density", density(entry->density), "How many triangles sit where one would do, seen from as far away as the thing is big.");
    fact_row("Average triangle", length(entry->edge));
    fact_row("Parts", to_string(entry->parts));
    fact_row("On disk", entry->treated ? format::bytes(static_cast<double>(entry->original_bytes)) + " > " + format::bytes(static_cast<double>(entry->bytes)) : format::bytes(static_cast<double>(entry->bytes)));
    fact_row("In the open world", entry->uses ? to_string(entry->uses) + (entry->uses == 1 ? " time" : " times") : "not placed");

    // what to do about it
    ImGui::Dummy(ImVec2(0, scaled(8.0f)));
    const char* blocker = Blocker();
    const ImVec2 wide(-1.0f, scaled(30.0f));
    string error;
    vector<string> paths(m_selected.begin(), m_selected.end());
    ImGui::BeginDisabled(blocker != nullptr);
    if (paths.size() > 1)
    {
        size_t treatable = 0, restorable = 0;
        for (const string& path : paths)
        {
            const Entry* selected = FindEntry(path);
            treatable  += selected && selected->locked.empty() && !selected->treated ? 1 : 0;
            restorable += selected && selected->treated ? 1 : 0;
        }
        if (treatable > 0 && editor_ui::primary_button(("Optimize " + to_string(treatable) + " selected").c_str(), wide))
        {
            m_confirm_paths.clear();
            copy_if(paths.begin(), paths.end(), back_inserter(m_confirm_paths), [&](const string& path) { const Entry* e = FindEntry(path); return e && e->locked.empty() && !e->treated; });
            m_confirm_open = true;
        }
        if (restorable > 0 && ImGuiSp::button(("Restore " + to_string(restorable) + " originals").c_str(), wide))
        {
            erase_if(paths, [&](const string& path) { const Entry* e = FindEntry(path); return !e || !e->treated; });
            Restore(paths, error);
        }
    }
    else if (entry->locked.empty())
    {
        if (editor_ui::primary_button(entry->treated ? "Optimize again" : "Optimize", wide))
        {
            Apply({ m_current }, error);
        }
        toolbar::tooltip("Writes the light version over the file. The original is kept and can be restored.");
        if (entry->treated && ImGuiSp::button("Restore original", wide))
        {
            Restore({ m_current }, error);
        }
    }
    ImGui::EndDisabled();
    if (!error.empty())
    {
        m_error = error;
    }
    if (blocker)
    {
        editor_ui::layout::caption(blocker);
    }
    if (!m_message.empty())
    {
        editor_ui::layout::note(m_message.c_str(), style::color_ok);
    }
    if (!m_error.empty())
    {
        editor_ui::layout::note(m_error.c_str(), style::color_error);
    }
    ImGui::EndChild();
}

void MeshDoctor::DrawTextures(const float width, const float height)
{
    ImGui::BeginChild("##textures", ImVec2(width, height));
    if (m_texture_rows.empty())
    {
        editor_ui::empty_state(m_textures_scanned ? "Nothing here" : "Looking at every texture", m_textures_scanned ? "No texture matches this search." : "Sizes and exact copies, nothing is changed.");
        ImGui::EndChild();
        return;
    }
    ImGui::EditorUi::push_table_style();
    if (ImGui::BeginTable("##table", 4, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV, ImVec2(-1, -1)))
    {
        ImGui::TableSetupColumn("Texture", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Pixels", ImGuiTableColumnFlags_WidthFixed, scaled(92.0f));
        ImGui::TableSetupColumn("On disk", ImGuiTableColumnFlags_WidthFixed, scaled(72.0f));
        ImGui::TableSetupColumn("Issue", ImGuiTableColumnFlags_WidthFixed, scaled(84.0f));
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_texture_rows.size()));
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; row++)
            {
                const TextureEntry& texture = m_textures[m_texture_rows[row]];
                ImGui::PushID(row);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                const ImVec2 cursor = ImGui::GetCursorScreenPos();
                if (ImGui::Selectable("##row", m_current_texture == texture.path, ImGuiSelectableFlags_SpanAllColumns))
                {
                    m_current_texture = texture.path;
                    m_image           = make_shared<RHI_Texture>();
                    m_image->LoadFromFile(texture.path);
                    if (m_image->GetWidth() > 0 && m_image->GetHeight() > 0)
                    {
                        m_image->PrepareForGpu();
                    }
                    else
                    {
                        m_image.reset();
                    }
                }
                toolbar::tooltip(texture.path.c_str());
                const string name   = FileSystem::GetFileNameFromFilePath(texture.path);
                const string folder = FileSystem::GetDirectoryFromFilePath(texture.path);
                ImDrawList* draw    = ImGui::GetWindowDrawList();
                draw->AddText(cursor, ImGui::EditorUi::color(style::color_text), name.c_str());
                draw->AddText(ImVec2(cursor.x + ImGui::CalcTextSize(name.c_str()).x + scaled(10.0f), cursor.y), ImGui::EditorUi::color(style::color_text_faint), folder.c_str());
                ImGui::TableSetColumnIndex(1);
                editor_ui::text_right(texture.width ? (to_string(texture.width) + " x " + to_string(texture.height)).c_str() : "-", texture.oversized ? style::color_warning : style::color_text_muted);
                ImGui::TableSetColumnIndex(2);
                editor_ui::text_right(format::bytes(static_cast<double>(texture.bytes)).c_str(), style::color_text_muted);
                ImGui::TableSetColumnIndex(3);
                const bool copy = !texture.duplicate_of.empty();
                ImGui::TextColored(copy || texture.oversized ? style::color_warning : style::color_text_faint, "%s", copy ? "Exact copy" : texture.oversized ? "Over 4k" : "-");
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::EditorUi::pop_table_style();
    ImGui::EndChild();
}

void MeshDoctor::DrawImage(const float width, const float height)
{
    ImGui::BeginChild("##image", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 size(std::max(1.0f, ImGui::GetContentRegionAvail().x), std::max(1.0f, ImGui::GetContentRegionAvail().y));
    ImGui::GetWindowDrawList()->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y), ImGui::EditorUi::color(style::color_canvas_deep), scaled(6.0f));
    if (m_image)
    {
        const float fit = std::min((size.x - scaled(24.0f)) / static_cast<float>(m_image->GetWidth()), (size.y - scaled(24.0f)) / static_cast<float>(m_image->GetHeight()));
        const ImVec2 shown(static_cast<float>(m_image->GetWidth()) * fit, static_cast<float>(m_image->GetHeight()) * fit);
        ImGui::SetCursorScreenPos(ImVec2(min.x + (size.x - shown.x) * 0.5f, min.y + (size.y - shown.y) * 0.5f));
        ImGuiSp::image(m_image.get(), shown);
    }
    else
    {
        editor_ui::empty_state(m_current_texture.empty() ? "Pick a texture from the list" : "This one cannot be shown", nullptr);
    }
    ImGui::EndChild();
}

void MeshDoctor::DrawTextureInspector(const float width, const float height)
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(12.0f), scaled(10.0f)));
    ImGui::BeginChild("##texture_inspector", ImVec2(width, height), ImGuiChildFlags_Borders);
    ImGui::PopStyleVar();
    const auto found = find_if(m_textures.begin(), m_textures.end(), [&](const TextureEntry& texture) { return texture.path == m_current_texture; });
    if (found == m_textures.end())
    {
        editor_ui::empty_state("No texture selected", "The ones with an issue come first, then the biggest.");
        ImGui::EndChild();
        return;
    }
    ImGui::PushFont(Editor::font_bold, 0.0f);
    ImGui::TextWrapped("%s", FileSystem::GetFileNameFromFilePath(found->path).c_str());
    ImGui::PopFont();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(style::color_text_faint, "%s", FileSystem::GetDirectoryFromFilePath(found->path).c_str());
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, scaled(6.0f)));
    fact_row("Pixels", to_string(found->width) + " x " + to_string(found->height));
    fact_row("On disk", format::bytes(static_cast<double>(found->bytes)));
    ImGui::Dummy(ImVec2(0, scaled(6.0f)));
    if (found->oversized)
    {
        editor_ui::layout::note("Larger than 4k. Only something that fills the whole screen up close can show that much.", style::color_warning);
    }
    if (!found->duplicate_of.empty())
    {
        editor_ui::layout::note(("Exactly the same picture as " + found->duplicate_of).c_str(), style::color_warning);
        if (ImGuiSp::button("Copy the other path", ImVec2(-1.0f, 0.0f)))
        {
            ImGui::SetClipboardText(found->duplicate_of.c_str());
        }
    }
    if (ImGuiSp::button("Copy path", ImVec2(-1.0f, 0.0f)))
    {
        ImGui::SetClipboardText(found->path.c_str());
    }
    ImGui::EndChild();
}

void MeshDoctor::DrawConfirmation()
{
    if (m_confirm_open)
    {
        ImGui::OpenPopup("Optimize these meshes?");
        m_confirm_open = false;
    }
    if (!ImGui::BeginPopupModal("Optimize these meshes?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    uint64_t triangles = 0, saved = 0;
    for (const string& path : m_confirm_paths)
    {
        if (const Entry* entry = FindEntry(path))
        {
            triangles += entry->triangles;
            saved     += entry->SavedTriangles();
        }
    }
    ImGui::Text("%zu files, %s triangles.", m_confirm_paths.size(), format::compact(static_cast<double>(triangles)).c_str());
    ImGui::Text("About %s of them go at normal strength.", format::compact(static_cast<double>(saved)).c_str());
    ImGui::TextColored(style::color_text_muted, "The originals are kept, all of this can be undone.");
    ImGui::Dummy(ImVec2(0, scaled(6.0f)));
    if (editor_ui::primary_button("Optimize", ImVec2(scaled(120.0f), 0.0f)))
    {
        string error;
        if (!Apply(m_confirm_paths, error))
        {
            m_error = error;
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGuiSp::button("Cancel", ImVec2(scaled(90.0f), 0.0f)))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void MeshDoctor::OnTickVisible()
{
    DrawToolbar();
    DrawSummary();

    const ImVec2 available = ImGui::GetContentRegionAvail();
    const float gap        = scaled(8.0f);
    const float inspector  = scaled(290.0f);
    const float list       = clamp(available.x * 0.38f, scaled(440.0f), scaled(620.0f));
    const float preview    = max(scaled(240.0f), available.x - inspector - list - gap * 2.0f);
    const float height     = max(scaled(200.0f), available.y);
    if (m_tab == 0)
    {
        DrawMeshes(list, height);
        ImGui::SameLine(0, gap);
        DrawPreview(preview, height);
        ImGui::SameLine(0, gap);
        DrawInspector(inspector, height);
    }
    else
    {
        DrawTextures(list, height);
        ImGui::SameLine(0, gap);
        DrawImage(preview, height);
        ImGui::SameLine(0, gap);
        DrawTextureInspector(inspector, height);
    }
    DrawConfirmation();
}
