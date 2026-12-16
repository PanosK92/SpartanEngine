/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "WorldMap.h"
#include "MapTerrain.h"
#include "Hud.h"
#include "ImGui.h"
#include "imgui/source/imgui.h"
#include "imgui/source/imgui_internal.h"
#include "../car/Car.h"
#include "../core/Engine.h"
#include "../core/ThreadPool.h"
#include "../core/Timer.h"
#include "../core/Window.h"
#include "../input/Input.h"
#include "../profiling/Profiler.h"
#include "../rhi/RHI_Texture.h"
#include "../world/RoadTrafficWorld.h"
#include "../world/components/Camera.h"
#include "../world/components/Traffic.h"
#include <array>
#include <charconv>
#include <span>

namespace spartan::world_map
{
    using namespace std;
    using namespace math;

    namespace
    {
        constexpr ImU32 ink   = IM_COL32(8, 15, 24, 235);
        constexpr ImU32 white = IM_COL32(247, 251, 255, 255);
        constexpr ImU32 blue  = IM_COL32(71, 158, 255, 255);
        constexpr ImU32 gold  = IM_COL32(255, 193, 61, 255);
        constexpr ImU32 ocean = IM_COL32(9, 41, 71, 255);

        Vector2 xz(const Vector3& p) { return {p.x, p.z}; }
        ImVec2 pixel(Vector2 p) { return {p.x, p.y}; }

        // Screen coordinates include the editor viewport offset.
        struct View
        {
            Vector2 min, max;
            Vector2 center;
            float scale; // pixels per metre
            Vector2 up = {0, 1}; // world XZ direction at the top of the map

            Vector2 Mid() const { return (min + max) * 0.5f; }
            // Project onto right and down. The screen Y flip makes this transform its own inverse.
            Vector2 Direction(Vector2 d) const
            {
                return {up.y * d.x - up.x * d.y, -up.x * d.x - up.y * d.y};
            }
            Vector2 Screen(Vector2 p) const { return Mid() + Direction(p - center) * scale; }
            Vector2 WorldPoint(Vector2 p) const { return center + Direction(p - Mid()) / scale; }
            bool Inside(Vector2 p, Vector2 pad = {}) const
            {
                return p.x >= min.x + pad.x && p.y >= min.y + pad.y && p.x <= max.x - pad.x && p.y <= max.y - pad.y;
            }
        };

        enum PlaceType { Garage, CarCare, TuneShop, RaceMeet, Landmark, Planned, PlaceTypeCount };

        struct TagStyle
        {
            string tag;
            PlaceType type;
            int priority;
        };
        vector<TagStyle> place_styles;

        struct Overlay
        {
            float section_metres = 0;
            unordered_map<uint64_t, set<size_t>> highlights;
            unordered_map<string, bool> visibility;
        } overlay;

        struct Road
        {
            uint64_t id;
            vector<Vector2> points;
            vector<float> heights;
            vector<size_t> section_ends;
            float length = 0;
            Vector2 min, max;
            float width;
            bool main;

            Vector3 Point(size_t i) const { return {points[i].x, heights[i], points[i].y}; }

            void AddPoint(const Vector3& point)
            {
                if (overlay.section_metres > 0 && !points.empty())
                {
                    // Share boundary samples between adjacent highlights, even on
                    // straight roads with long gaps between spline frames.
                    const Vector3 a = Point(points.size() - 1);
                    const float distance = Vector3::Distance(a, point);
                    const float end = length + distance;
                    for (float d = float(section_ends.size() + 1) * overlay.section_metres; d < end; d += overlay.section_metres)
                    {
                        if (d > length)
                        {
                            const Vector3 p = a.Lerp(point, (d - length) / distance);
                            points.push_back(xz(p));
                            heights.push_back(p.y);
                        }
                        section_ends.push_back(points.size() - 1);
                    }
                    length = end;
                }
                points.push_back(xz(point));
                heights.push_back(point.y);
                min.x = std::min(min.x, point.x);
                min.y = std::min(min.y, point.z);
                max.x = std::max(max.x, point.x);
                max.y = std::max(max.y, point.z);
            }
        };

        struct MapLayer
        {
            const char* name;
            ImU32 color;
            bool visible = true;
        };

        struct Place
        {
            uint64_t id;
            Vector2 point;
            string name;
            int priority;
            PlaceType type;

            bool Primary() const { return priority < 0 || type < Landmark; }
        };

        struct Footprint
        {
            Vector2 point, side, front;
            float radius;
        };

        struct Atlas
        {
            double next_scan = 0;
            uint64_t revision = 0;
            uint64_t roads_key = 0;
            uint64_t traffic_id = 0;
            bool roads_edited = false;
            vector<Road> roads;
            vector<Place> places;
            vector<Footprint> buildings;
            unique_ptr<road_traffic::Network> edited_network;
            // Keep filters across map opens and apply them to the minimap too.
            array<MapLayer, PlaceTypeCount> layers = {{
                {"Garage", blue},
                {"Car Care", IM_COL32(68, 231, 217, 255)},
                {"Tune Shop", IM_COL32(255, 151, 85, 255)},
                {"Race meets", IM_COL32(203, 255, 72, 255)},
                {"Landmarks", white},
                {"Planned", IM_COL32(210, 182, 255, 255), false}
            }};
        } atlas;

        struct Destination
        {
            bool set = false;
            uint64_t place_id = 0;
            Vector2 point;
            string name;
            vector<Vector2> route;
            size_t first = 0;
            float remaining = 0;
            Vector2 origin;
            double next_check = 0;
            float distance = 0;
        } target;

        struct Controls
        {
            bool open = false;
            bool gamepad = false;
            bool crosshair = false;
            bool cursor_visible = false;
            bool pressed = false;
            bool dragging = false;
            bool select = false;
            int layer = 0;
            Vector2 click;
            Vector2 start;
            Vector2 center;
            float zoom = 1;
        } map;

        struct Player
        {
            Entity* entity = nullptr;
            bool driving = false;
        };

        Player player()
        {
            if (!Engine::IsFlagSet(EngineMode::Playing) || World::IsPlayBooting() || World::GetActiveCameraOverride())
                return {};
            if (Car* car = Car::GetViewed())
                return {car->IsCinematic() || car->IsCameraScripted() ? nullptr : car->GetRootEntity(), true};
            Camera* camera = World::GetGameplayCamera();
            return {camera ? camera->GetEntity() : nullptr};
        }

        void add_building(Entity* e, vector<Footprint>& buildings)
        {
            Render* render = e->GetComponent<Render>();
            Physics* body = e->GetComponent<Physics>();
            if (!render || !render->GetMesh() || render->HasInstancing() ||
                (body && (!body->IsStatic() || body->GetBodyType() == BodyType::Heightfield || body->GetBodyType() == BodyType::Plane)) ||
                (e->GetParent() && e->GetParent()->GetComponent<Spline>()))
                return;

            const auto& bounds = render->GetBoundingBoxMesh();
            const Vector3 size = bounds.GetSize() * e->GetScale();
            if (!size.IsFinite() || size.x < 3 || size.z < 3 || max(size.x, size.z) > 250)
                return;
            const Material* material = render->GetMaterial();
            if ((!body || size.y < 2) && !(material && material->GetObjectName().ends_with("_roof")) &&
                !(body && min(size.x, size.z) >= 10 && size.y > 0.15f))
                return;
            buildings.push_back({xz(e->GetMatrix() * bounds.GetCenter()), xz(e->GetRight()) * (size.x * 0.5f),
                xz(e->GetForward()) * (size.z * 0.5f), max(size.x, size.z)});
        }

        void add_place(Entity* e)
        {
            string name;
            for (const string& tag : e->GetTags())
                if (tag.starts_with("map_label=") && tag.size() > 10)
                    name = tag.substr(10);

            PlaceType type = Landmark;
            if (e->HasTag("race_meet"))
            {
                // Route to the drive-up arch, even if the courses start elsewhere.
                const auto courses = e->GetChildren();
                if (none_of(courses.begin(), courses.end(), [](Entity* course)
                    { return course->GetActive() && (course->HasTag("race_sprint") || course->HasTag("race_circuit")); }))
                    return;
                type = RaceMeet;
                if (name.empty())
                {
                    name = e->GetObjectName();
                    for (char& c : name) c = ImToUpper(c);
                }
            }
            if (name.empty()) return;
            int priority = type == RaceMeet ? -1 : 3;
            for (const auto& style : place_styles)
            {
                if (!e->HasTag(style.tag)) continue;
                type = style.type;
                priority = style.priority;
                break;
            }
            if (const auto it = overlay.visibility.find(e->GetObjectName()); it != overlay.visibility.end())
            {
                if (!it->second) return;
                if (type == Planned || type == PlaceTypeCount) type = Landmark;
            }
            if (type == PlaceTypeCount) return;
            atlas.places.push_back({e->GetObjectId(), xz(e->GetPosition()), name, priority, type});
            const Place& place = atlas.places.back();
            if (target.place_id == place.id)
            {
                if (target.point != place.point) target.next_check = 0;
                target.point = place.point;
                target.name = place.name;
            }
        }

        // Recheck membership, labels and static footprints at low frequency. A spline
        // rebuild also wakes the map immediately. No entity or frame pointers survive.
        void refresh_features()
        {
            const double now = Timer::GetTimeSec();
            const uint64_t revision = Spline::GetRoadNetworkRevision();
            if ((now < atlas.next_scan && atlas.revision == revision) || Spline::HasPendingRoadWork())
                return;

            SP_PROFILE_CPU();
            atlas.next_scan = now + 1.0;
            atlas.revision = revision;
            atlas.places.clear();
            atlas.buildings.clear();

            // The island has tens of thousands of entities. Scan stable ranges in
            // parallel, then merge in world order for road hashes and label priority.
            struct Batch
            {
                vector<Entity*> features;
                vector<Footprint> buildings;
            };
            const auto& entities = World::GetEntities();
            array<Batch, 16> batches;
            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
            {
                Batch& batch = batches[first];
                const size_t end = entities.size() * last / batches.size();
                for (size_t i = entities.size() * first / batches.size(); i < end; ++i)
                {
                    Entity* e = entities[i];
                    if (!e->GetActive()) continue;
                    const bool spline = e->GetComponent<Spline>() != nullptr;
                    if (spline || e->GetComponent<Traffic>() || !e->GetTags().empty())
                        batch.features.push_back(e);
                    if (!spline && !e->IsTransient()) add_building(e, batch.buildings);
                }
            }, static_cast<uint32_t>(batches.size()));

            uint64_t traffic_id = 0;
            vector<Entity*> splines;
            generated_cache::Hash key;
            key.Add(revision);
            for (const Batch& batch : batches)
                atlas.buildings.insert(atlas.buildings.end(), batch.buildings.begin(), batch.buildings.end());
            for (const Batch& batch : batches)
            for (Entity* e : batch.features)
            {
                if (Spline* spline = e->GetComponent<Spline>())
                {
                    // The road profile also grades broad patches of ground such as airfields.
                    if (spline->GetMeshEnabled() && !spline->IsAttached() && spline->GetProfile() == SplineProfile::Road &&
                        spline->GetRoadFrames().size() >= 2 && spline->GetRoadWidth() <= 80.0f)
                    {
                        key.Add(e->GetObjectId());
                        key.Add(e->GetTransformRevision());
                        key.Add(spline->GetRoadFramesRevision());
                        key.Add(spline->GetRoadWidth());
                        key.Add(e->HasTag("main"));
                        splines.push_back(e);
                    }
                    continue;
                }
                if (e->GetComponent<Traffic>()) traffic_id = e->GetObjectId();
                add_place(e);
            }
            stable_sort(atlas.places.begin(), atlas.places.end(), [](const Place& a, const Place& b) { return a.priority < b.priority; });

            if (key.value == atlas.roads_key && traffic_id == atlas.traffic_id) return;
            // A moved or disabled road can change the map without changing the traffic component.
            atlas.traffic_id = traffic_id;
            atlas.roads_edited = atlas.roads_key != 0;
            atlas.roads_key = key.value;
            atlas.edited_network.reset();
            atlas.roads.clear();
            target.next_check = 0;
            for (Entity* e : splines)
            {
                Spline* spline = e->GetComponent<Spline>();
                const auto& frames = spline->GetRoadFrames();
                Road& road = atlas.roads.emplace_back();
                road.id = e->GetObjectId();
                road.width = spline->GetRoadWidth() * fabsf(e->GetScale().x);
                road.main = e->HasTag("main");
                road.points.reserve(frames.size());
                road.heights.reserve(frames.size());
                road.min = road.max = xz(e->GetMatrix() * frames.front().position);
                for (const auto& frame : frames)
                    road.AddPoint(e->GetMatrix() * frame.position);
                road.section_ends.push_back(road.points.size() - 1);
            }
        }

        void update_route(Vector2 position)
        {
            if (!target.set) return;
            target.distance = Vector2::Distance(position, target.point);
            if (target.distance < 25.0f)
            {
                target.route.clear();
                target.next_check = 0;
                return;
            }
            const double now = Timer::GetTimeSec();
            if (!Spline::HasPendingRoadWork() && (target.next_check == 0 ||
                (now >= target.next_check && Vector2::Distance(position, target.origin) > 15.0f)))
            {
                // Reuse traffic's graph until the roads change during play.
                Entity* owner = World::GetEntityById(atlas.traffic_id);
                Traffic* traffic = owner ? owner->GetComponent<Traffic>() : nullptr;
                if (!atlas.edited_network && (atlas.roads_edited || !traffic || traffic->GetRoadNetworkRevision() != atlas.revision))
                    atlas.edited_network = make_unique<road_traffic::Network>(road_traffic::BuildWorldNetwork());
                const auto& graph = atlas.edited_network ? *atlas.edited_network : traffic->GetRoadNetwork();
                target.next_check = now + 0.4;
                target.origin = position;
                target.first = 0;
                target.route.clear();
                for (const Vector3& p : road_traffic::FindRoute(graph, {position.x, 0.0f, position.y}, {target.point.x, 0.0f, target.point.y}))
                    target.route.push_back(xz(p));
                target.remaining = target.route.empty() ? 0.0f : Vector2::Distance(target.point, target.route.back());
                for (size_t i = 1; i < target.route.size(); ++i)
                    target.remaining += Vector2::Distance(target.route[i - 1], target.route[i]);
            }

            // Advance along the first few lane samples between route solves. Don't count
            // the distance already travelled as a detour back to the previous origin.
            if (target.route.empty()) return;
            size_t nearest = target.first;
            for (size_t i = target.first + 1; i < min(target.first + 40, target.route.size()); ++i)
            {
                if (Vector2::DistanceSquared(position, target.route[i]) < Vector2::DistanceSquared(position, target.route[nearest]))
                    nearest = i;
            }
            while (target.first < nearest)
            {
                target.remaining -= Vector2::Distance(target.route[target.first], target.route[target.first + 1]);
                ++target.first;
            }
            if (target.distance < Vector2::Distance(target.point, target.route.back()) || target.first + 1 == target.route.size())
            {
                target.route.clear();
                return;
            }
            target.distance = Vector2::Distance(position, target.route[target.first]) + target.remaining;
        }

        float ui_scale()
        {
            const Vector2 size = hud::get_size();
            return clamp(min(size.x / 1400.0f, size.y / 840.0f), 0.78f, 1.8f);
        }

        View view_for(Vector2 position)
        {
            const Vector2 size = hud::get_size();
            const Vector2 origin = hud::get_origin();
            const float s = ui_scale();
            if (map.open)
            {
                const Vector2 span = map_terrain::GetMax() - map_terrain::GetMin();
                const float fit = min(size.x / span.x, (size.y - 92 * s) / span.y);
                return {origin, origin + size, map.center, max(0.0001f, fit) * map.zoom};
            }
            const float w = min(size.x * 0.32f, 280.0f * s);
            const Vector2 corner = origin + Vector2(26 * s, size.y - 26 * s);
            return {corner - Vector2(0.0f, w * 0.68f), corner + Vector2(w, 0.0f), position, w / 970.0f};
        }

        void close_map()
        {
            if (!map.open) return;
            Engine::SetFlag(EngineMode::Paused, false);
            if (!Engine::IsHeadless()) Input::SetMouseCursorVisible(map.cursor_visible);
            map = {};
        }

        constexpr float legend_header = 32, legend_row = 32;

        ImRect legend_bounds(const View& view, float s)
        {
            const Vector2 corner = view.min + Vector2(24, 76) * s;
            return {pixel(corner), pixel(corner + Vector2(196.0f, legend_header + float(PlaceTypeCount) * legend_row + 6) * s)};
        }

        int hovered_layer(const ImRect& bounds, float s, Vector2 mouse)
        {
            const float y = (mouse.y - bounds.Min.y) / s - legend_header;
            return bounds.Contains(pixel(mouse)) && y >= 0 && y < float(PlaceTypeCount) * legend_row ? int(y / legend_row) : -1;
        }

        void navigate(Vector2 position)
        {
            const View view = view_for(position);
            const Vector2 mouse = hud::get_origin() + hud::get_mouse_position();
            const float s = ui_scale();
            const ImRect legend = legend_bounds(view, s);
            const bool over = view.Inside(mouse) && !legend.Contains(pixel(mouse));
            auto toggle = [](int i) { atlas.layers[i].visible = !atlas.layers[i].visible; };
            if (Input::GetKeyDown(KeyCode::Click_Left) && legend.Contains(pixel(mouse)))
            {
                map.gamepad = map.crosshair = false;
                const int row = hovered_layer(legend, s, mouse);
                if (row >= 0) toggle(row);
            }
            for (int i = 0; i < PlaceTypeCount; ++i)
            {
                if (Input::GetKeyDown(static_cast<KeyCode>(int(KeyCode::Alpha1) + i)))
                {
                    map.gamepad = false;
                    toggle(i);
                }
            }
            const int step = int(Input::GetKeyDown(KeyCode::DPad_Down)) - int(Input::GetKeyDown(KeyCode::DPad_Up));
            const bool switch_layer = Input::GetKeyDown(KeyCode::DPad_Left) || Input::GetKeyDown(KeyCode::DPad_Right);
            if (step || switch_layer)
            {
                map.gamepad = map.crosshair = true;
                map.layer = (map.layer + step + PlaceTypeCount) % PlaceTypeCount;
                if (switch_layer) toggle(map.layer);
            }
            const float wheel = over ? Input::GetMouseWheelDelta().y : 0.0f;
            const float dt = min(0.1f, static_cast<float>(Timer::GetDeltaTimeRealSec()));
            Vector2 pan = Input::GetGamepadThumbStickLeft();
            pan.x += float(Input::GetKey(KeyCode::Arrow_Right)) - float(Input::GetKey(KeyCode::Arrow_Left));
            pan.y += float(Input::GetKey(KeyCode::Arrow_Down)) - float(Input::GetKey(KeyCode::Arrow_Up));
            const float zoom = float(Input::GetKey(KeyCode::Right_Shoulder)) - float(Input::GetKey(KeyCode::Left_Shoulder));
            if (pan != Vector2::Zero || zoom != 0)
            {
                map.crosshair = true;
                map.gamepad = Input::IsGamepadConnected();
                map.center += pan * Vector2(1.0f, -1.0f) * (dt * 550.0f * ui_scale() / view.scale);
            }
            if (wheel || zoom)
            {
                const float previous = map.zoom;
                map.zoom = clamp(map.zoom * exp2f(wheel * 0.36f + zoom * dt * 2.2f), 1.0f, 72.0f);
                if (wheel)
                {
                    map.crosshair = false;
                    map.gamepad = false;
                    map.center += (view.WorldPoint(mouse) - view.center) * (1.0f - previous / map.zoom);
                }
            }
            if (over && Input::GetKeyDown(KeyCode::Click_Left))
            {
                map.crosshair = false;
                map.gamepad = false;
                map.pressed = true;
                map.click = mouse;
                map.start = view.center;
            }
            if (map.pressed)
            {
                if (over && Vector2::Distance(mouse, map.click) > 4) map.dragging = true;
                if (over && map.dragging) map.center = map.start + (map.click - mouse) / Vector2(view.scale, -view.scale);
                if (!Input::GetKey(KeyCode::Click_Left))
                {
                    map.select = over && !map.dragging;
                    map.pressed = map.dragging = false;
                }
            }
            if (Input::GetKeyDown(KeyCode::Home) || Input::GetKeyDown(KeyCode::Button_North))
            {
                map.center = position;
                map.zoom = max(map.zoom, 12.0f);
            }
            if (Input::GetKeyDown(KeyCode::Button_South) || Input::GetKeyDown(KeyCode::Enter))
            {
                map.select = true;
                map.click = view.Mid();
            }
            if ((over && Input::GetKeyDown(KeyCode::Click_Right)) || Input::GetKeyDown(KeyCode::Button_West) ||
                Input::GetKeyDown(KeyCode::Backspace))
                target = {};

            const Vector2 low = map_terrain::GetMin();
            const Vector2 high = map_terrain::GetMax();
            map.center.x = clamp(map.center.x, low.x, high.x);
            map.center.y = clamp(map.center.y, low.y, high.y);
            if (map.zoom == 1 && (wheel < 0 || zoom < 0)) map.center = (low + high) * 0.5f;
        }

        string distance_text(float metres)
        {
            char text[32];
            if (metres < 1000) snprintf(text, sizeof(text), "%.0f m", metres);
            else snprintf(text, sizeof(text), "%.1f km", metres / 1000);
            return text;
        }

        void label(ImDrawList* dl, Vector2 point, const string& text, float size, ImU32 color, float align = 0.0f, bool halo = false)
        {
            ImFont* font = gui::font_bold;
            if (align) point.x -= font->CalcTextSizeA(size, FLT_MAX, 0, text.c_str()).x * align;
            point.y -= size * 0.5f;
            if (halo)
            {
                for (Vector2 offset : {Vector2(-1, 0), Vector2(1, 0), Vector2(0, -1), Vector2(0, 1)})
                    dl->AddText(font, size, pixel(point + offset), ink, text.c_str());
            }
            dl->AddText(font, size, pixel(point), color, text.c_str());
        }

        void marker(ImDrawList* dl, Vector2 center, PlaceType type, float s, bool primary = false)
        {
            const ImU32 color = atlas.layers[type].color;
            auto p = [&](int x, int y) { return pixel(center + Vector2(x, y) * s); };
            if ((type == Landmark || type == Planned) && !primary)
            {
                dl->AddCircleFilled(pixel(center), (type == Landmark ? 4.1f : 6.5f) * s, ink);
                if (type == Landmark) dl->AddCircleFilled(pixel(center), 2.5f * s, color);
                else dl->AddQuad(p(0,-5), p(5,0), p(0,5), p(-5,0), color, 2 * s);
                return;
            }
            dl->AddCircleFilled(pixel(center), 12 * s, ink);
            dl->AddCircle(pixel(center), 10 * s, color, 0, 1.5f * s);
            if (type == Landmark || type == Planned)
            {
                dl->AddQuadFilled(p(0,-6), p(6,0), p(0,6), p(-6,0), color);
                dl->AddCircleFilled(pixel(center), 2 * s, ink);
            }
            else if (type == Garage)
            {
                dl->AddTriangleFilled(p(-7,0), p(0,-6), p(7,0), color);
                dl->AddRectFilled(p(-5,0), p(5,5), color);
                dl->AddRectFilled(p(-3,1), p(3,5), ink);
            }
            else if (type == CarCare)
            {
                dl->AddTriangleFilled(p(-4,1), p(0,-7), p(4,1), color);
                dl->AddCircleFilled(p(0,2), 4.3f * s, color);
            }
            else if (type == TuneShop)
            {
                for (int y : {-4, 0, 4})
                {
                    dl->AddLine(p(-5,y), p(5,y), color, 1.5f * s);
                    dl->AddCircleFilled(p(y ? -2 : 2,y), 1.8f * s, color);
                }
            }
            else if (type == RaceMeet)
            {
                dl->AddLine(p(-5,-5), p(-5,6), color, 1.8f * s);
                for (int y = 0; y < 3; ++y)
                for (int x = y % 2; x < 3; x += 2)
                    dl->AddRectFilled(p(3*x-4,3*y-5), p(3*x-1,3*y-2), color);
            }
        }

        void draw_legend(ImDrawList* dl, const View& view, float s)
        {
            const ImRect box = legend_bounds(view, s);
            const int hover = map.gamepad ? map.layer : hovered_layer(box, s, hud::get_origin() + hud::get_mouse_position());
            const ImU32 muted = IM_COL32(159, 177, 196, 255);
            const float x = box.Min.x;
            dl->AddRectFilled(box.Min, box.Max, ink, 7 * s);
            label(dl, {x + 15 * s, box.Min.y + 17 * s}, "LEGEND", 13 * s, blue);
            label(dl, {box.Max.x - 15 * s, box.Min.y + 17 * s}, map.gamepad ? "D-PAD" : "FILTERS", 12 * s, muted, 1);
            for (int i = 0; i < PlaceTypeCount; ++i)
            {
                const MapLayer& layer = atlas.layers[i];
                const float y = box.Min.y + (legend_header + (i + 0.5f) * legend_row) * s;
                if (i == hover)
                    dl->AddRectFilled({x + 5 * s, y - 15 * s}, {box.Max.x - 5 * s, y + 15 * s}, IM_COL32(63, 97, 130, 160), 4 * s);
                marker(dl, {x + 23 * s, y}, static_cast<PlaceType>(i), s);
                label(dl, {x + 44 * s, y}, layer.name, 15 * s, layer.visible ? white : muted);
                if (!map.gamepad) label(dl, {x + 137 * s, y}, to_string(i + 1), 12 * s, muted, 0.5f);
                else if (i == hover) label(dl, {x + 137 * s, y}, "< >", 12 * s, white, 0.5f);
                dl->AddRectFilled({x + 153 * s, y - 7 * s}, {x + 181 * s, y + 7 * s},
                    layer.visible ? layer.color : IM_COL32(74, 88, 104, 255), 7 * s);
                dl->AddCircleFilled({x + (layer.visible ? 174 : 160) * s, y}, 5 * s, layer.visible ? ink : muted);
            }
        }

        // Keep every visible bend. Skip only sub-pixel samples and runs outside the clip rect.
        void path(ImDrawList* dl, const View& view, span<const Vector2> points, float width, ImU32 color)
        {
            if (points.size() < 2) return;
            static vector<ImVec2> line;
            auto flush = [&]()
            {
                if (line.size() > 1)
                {
                    const int count = static_cast<int>(line.size());
                    dl->AddPolyline(line.data(), count, IM_COL32(13, 24, 31, 202), width + 1.8f);
                    dl->AddPolyline(line.data(), count, color, width);
                }
                line.clear();
            };
            Vector2 a = view.Screen(points.front());
            const float gap = map.open ? 1.2f : 0.6f;
            for (size_t i = 1; i < points.size(); ++i)
            {
                const Vector2 b = view.Screen(points[i]);
                if (i + 1 != points.size() && Vector2::DistanceSquared(a, b) < gap * gap) continue;
                if (max(a.x, b.x) < view.min.x - width || min(a.x, b.x) > view.max.x + width ||
                    max(a.y, b.y) < view.min.y - width || min(a.y, b.y) > view.max.y + width)
                {
                    flush();
                }
                else
                {
                    if (line.empty()) line.push_back(pixel(a));
                    line.push_back(pixel(b));
                }
                a = b;
            }
            flush();
        }

        void draw_surface(ImDrawList* dl, const View& view, float s)
        {
            dl->AddRectFilled(pixel(view.min), pixel(view.max), ocean);
            const Vector2 low = map_terrain::GetMin();
            const Vector2 high = map_terrain::GetMax();
            RHI_Texture* texture = map_terrain::GetTexture();
            const float u = 0.5f / texture->GetWidth(), v = 0.5f / texture->GetHeight();
            dl->AddImageQuad(reinterpret_cast<ImTextureID>(texture),
                pixel(view.Screen({low.x, high.y})), pixel(view.Screen(high)),
                pixel(view.Screen({high.x, low.y})), pixel(view.Screen(low)),
                {u, 1 - v}, {1 - u, 1 - v}, {1 - u, v}, {u, v});

            if (view.scale > 0.09f)
            {
                for (const Footprint& house : atlas.buildings)
                {
                    if (house.radius * view.scale < 1.5f || !view.Inside(view.Screen(house.point), -house.radius * view.scale)) continue;
                    const auto a = pixel(view.Screen(house.point - house.side + house.front));
                    const auto b = pixel(view.Screen(house.point + house.side + house.front));
                    const auto c = pixel(view.Screen(house.point + house.side - house.front));
                    const auto d = pixel(view.Screen(house.point - house.side - house.front));
                    dl->AddQuadFilled(a, b, c, d, IM_COL32(210, 177, 145, 210));
                    dl->AddQuad(a, b, c, d, IM_COL32(66, 53, 46, 150));
                }
            }

            for (const Road& road : atlas.roads)
            {
                // Enclose all four corners of the rotated road bounds before culling.
                const Vector2 center = view.Screen((road.min + road.max) * 0.5f);
                const Vector2 half = (road.max - road.min) * (0.5f * view.scale);
                const Vector2 extent = half * fabsf(view.up.y) + Vector2(half.y, half.x) * fabsf(view.up.x);
                const float w = max(road.width * view.scale, (road.main ? 1.85f : 1.05f) * s);
                if (!view.Inside(center, -extent - w))
                    continue;
                if (overlay.section_metres <= 0)
                {
                    path(dl, view, road.points, w, road.main ? IM_COL32(255, 248, 222, 248) : IM_COL32(220, 227, 222, 222));
                    continue;
                }
                path(dl, view, road.points, w, IM_COL32(153, 165, 176, 200));
                const auto found = overlay.highlights.find(road.id);
                if (found == overlay.highlights.end()) continue;
                // One polyline per continuous run rather than outlining every section.
                const auto& sections = found->second;
                for (auto it = sections.begin(); it != sections.end() && *it < road.section_ends.size();)
                {
                    const size_t first = *it ? road.section_ends[*it - 1] : 0;
                    size_t end = *it++;
                    while (it != sections.end() && *it == end + 1 && *it < road.section_ends.size()) end = *it++;
                    const size_t last = road.section_ends[end];
                    path(dl, view, span<const Vector2>(road.points).subspan(first, last - first + 1),
                        max(w, 2.55f * s), IM_COL32(86, 232, 255, 255));
                }
            }
        }

        Vector2 edge(const View& view, Vector2 p, Vector2 inset)
        {
            const Vector2 half = (view.max - view.min) * 0.5f - inset;
            const Vector2 v = p - view.Mid();
            return view.Mid() + v / max({1.0f, fabsf(v.x) / half.x, fabsf(v.y) / half.y});
        }

        Vector2 north_marker(const View& view, float s)
        {
            const Vector2 north = view.Direction({0, 1});
            // Leave room for the footer without pushing north over the player on small maps.
            const Vector2 size = view.max - view.min;
            const float bottom = min(42 * s, size.y * 0.5f - 30 * s);
            return edge(view, view.Mid() + north * size.x, {18 * s, north.y > 0 ? bottom : 18 * s});
        }

        void places_and_selection(ImDrawList* dl, const View& view, Vector2 position, float s)
        {
            vector<ImRect> occupied;
            auto reserve = [&](Vector2 p, float r) { occupied.emplace_back(pixel(p - Vector2(r)), pixel(p + Vector2(r))); };
            if (map.open) occupied.push_back(legend_bounds(view, s));
            else reserve(north_marker(view, s), 12 * s);
            reserve(view.Screen(position), 17 * s);
            if (target.set) reserve(view.Screen(target.point), 18 * s);
            const Vector2 mouse = map.crosshair ? view.Mid() : hud::get_origin() + hud::get_mouse_position();
            const Place* selected = nullptr;
            const float top = view.min.y + (map.open ? 64.0f : 6.0f) * s;
            const float bottom = view.max.y - (map.open ? 55.0f : 30.0f) * s;
            auto fits = [&](const ImRect& rect)
            {
                return rect.Min.y >= top && rect.Max.y <= bottom && rect.Min.x >= view.min.x && rect.Max.x <= view.max.x &&
                    none_of(occupied.begin(), occupied.end(), [&](const ImRect& r) { return r.Overlaps(rect); });
            };
            // Reserve the destination icons first. A long race name should never
            // crowd a nearby shop or the garage off the map.
            struct Pin { const Place* place; Vector2 point; };
            vector<Pin> pins;
            const float badge = (map.open ? 12.0f : 10.0f) * s;
            for (const Place& place : atlas.places)
            {
                if (!atlas.layers[place.type].visible || target.place_id == place.id) continue;
                const Vector2 anchor = view.Screen(place.point);
                if (!view.Inside(anchor, 6 * s) || anchor.y < top || anchor.y > bottom) continue;
                if (!place.Primary())
                {
                    pins.push_back({&place, anchor});
                    continue;
                }
                // Keep destinations beneath the player arrow selectable at island scale.
                for (Vector2 offset : {Vector2::Zero, Vector2(-34, 0), Vector2(34, 0), Vector2(0, -34), Vector2(0, 34),
                    Vector2(-34, -34), Vector2(34, -34), Vector2(-34, 34), Vector2(34, 34)})
                {
                    if (!map.open && offset != Vector2::Zero) break;
                    const Vector2 p = anchor + offset * s;
                    if (!fits({pixel(p - Vector2(badge)), pixel(p + Vector2(badge))})) continue;
                    reserve(p, badge);
                    pins.push_back({&place, p});
                    break;
                }
            }
            for (const Pin& pin : pins)
            {
                const Place& place = *pin.place;
                const bool primary = place.Primary();
                const Vector2 p = pin.point;
                const float radius = primary ? badge : 6.5f * s;
                if (!primary && !fits({pixel(p - Vector2(radius)), pixel(p + Vector2(radius))})) continue;
                const float size = map.open ? max(13.0f, (primary ? 16.0f : 20.0f - place.priority * 2) * s) : max(11.0f, 13 * s);
                const float width = gui::font_bold->CalcTextSizeA(size, FLT_MAX, 0, place.name.c_str()).x;
                const float dx = 0.5f * width + radius + 10 * s, dy = size * 0.6f + radius + 5 * s;
                bool visible = primary;
                auto hit = [&](Vector2 cursor) { return Vector2::Distance(cursor, p) <= max(7.0f, radius); };
                bool hover = map.open && hit(mouse);
                bool clicked = map.select && hit(map.click);
                for (Vector2 offset : {Vector2(0.0f, -dy), Vector2(0.0f, dy), Vector2(dx, 0.0f), Vector2(-dx, 0.0f)})
                {
                    const Vector2 center = p + offset;
                    const Vector2 extent(width * 0.5f + 5 * s, size * 0.6f);
                    const ImRect text(pixel(center - extent), pixel(center + extent));
                    ImRect rect = text;
                    rect.Expand((!primary && map.open && map.zoom < 1.6f ? 9 : 4) * s);
                    if (!fits(rect)) continue;
                    occupied.push_back(rect);
                    visible = true;
                    hover |= map.open && text.Contains(pixel(mouse));
                    clicked |= map.select && text.Contains(pixel(map.click));
                    label(dl, center, place.name, size, hover ? gold : white, 0.5f, true);
                    break;
                }
                if (!visible) continue;
                if (clicked) selected = &place;
                if (!primary) reserve(p, radius);
                const Vector2 anchor = view.Screen(place.point);
                if (p != anchor) dl->AddLine(pixel(anchor), pixel(p), white, 1.5f * s);
                marker(dl, p, place.type, primary ? radius / 12 : s, primary);
                if (hover) dl->AddCircle(pixel(p), radius + 2 * s, gold, 0, 2 * s);
            }

            if (map.select)
            {
                map.select = false;
                const Vector2 point = selected ? selected->point : view.WorldPoint(map.click);
                const Vector2 low = map_terrain::GetMin();
                const Vector2 high = map_terrain::GetMax();
                if (map.click.y >= top && map.click.y <= bottom && point.x >= low.x && point.x <= high.x && point.y >= low.y && point.y <= high.y)
                {
                    target = {};
                    target.set = true;
                    target.place_id = selected ? selected->id : 0;
                    target.point = point;
                    target.name = selected ? selected->name : "WAYPOINT";
                }
            }
        }

        void draw_guidance(ImDrawList* dl, const View& view, Vector2 position, Vector2 forward, float s)
        {
            const Vector2 player_pos = view.Screen(position);
            if (target.set)
            {
                const Vector2 finish = view.Screen(target.point);

                // Dots cover just the off-road gaps. A disconnected waypoint gets a bearing only.
                auto dots = [&](Vector2 from, Vector2 to)
                {
                    const float length = Vector2::Distance(from, to);
                    if (length < 1) return;
                    const Vector2 dir = (to - from) / length;
                    const float nearest = Vector2::Distance(from, view.Mid());
                    const float diagonal = (view.max - view.min).Length();
                    for (float d = max(0.0f, nearest - diagonal); d < min(length, nearest + diagonal); d += 10 * s)
                        dl->AddCircleFilled(pixel(from + dir * d), 1.85f * s, gold);
                };
                if (!target.route.empty())
                {
                    path(dl, view, span<const Vector2>(target.route).subspan(target.first), 5 * s, gold);
                    dots(player_pos, view.Screen(target.route[target.first]));
                    dots(view.Screen(target.route.back()), finish);
                }
                else
                {
                    dots(player_pos, finish);
                }

                Vector2 pin = edge(view, finish, 14 * s);
                if (!view.Inside(finish, 14 * s))
                {
                    const Vector2 dir = (finish - pin).Normalized() * s;
                    const Vector2 side(-dir.y, dir.x);
                    dl->AddTriangleFilled(pixel(pin + dir * 12), pixel(pin + side * 7), pixel(pin - side * 7), gold);
                }
                dl->AddCircleFilled(pixel(pin), 10 * s, ink);
                dl->AddCircleFilled(pixel(pin), 8 * s, gold);
                dl->AddCircleFilled(pixel(pin), 3.5f * s, ink);
            }

            const Vector2 center = edge(view, player_pos, 16 * s);
            const Vector2 dir = view.Direction(forward);
            const Vector2 side(-dir.y, dir.x);
            dl->AddCircleFilled(pixel(center), 16 * s, IM_COL32(7, 23, 42, 159));
            auto arrow = [&](float r, ImU32 color)
            {
                dl->AddTriangleFilled(pixel(center + dir * r), pixel(center + (side * 0.72f - dir * 0.68f) * r),
                    pixel(center - (side * 0.72f + dir * 0.68f) * r), color);
            };
            arrow(15 * s, white);
            arrow(10 * s, blue);
        }

        void draw_controls(ImDrawList* dl, const View& view, float s)
        {
            const float width = view.max.x - view.min.x;
            const float y = view.max.y - 26 * s;
            float x = view.min.x + 24 * s;
            auto hint = [&](const char* key, const char* action)
            {
                const float w = gui::font_bold->CalcTextSizeA(13 * s, FLT_MAX, 0, key).x + 16 * s;
                dl->AddRectFilled({x, y - 11 * s}, {x + w, y + 11 * s}, white, 4 * s);
                label(dl, {x + w * 0.5f, y}, key, 13 * s, ink, 0.5f);
                x += w + 8 * s;
                label(dl, {x, y}, action, 15 * s, white);
                x += gui::font_bold->CalcTextSizeA(15 * s, FLT_MAX, 0, action).x + 23 * s;
            };
            hint(map.gamepad ? "A" : "Click", "Set waypoint");
            hint(map.gamepad ? "X" : "Right click", "Clear");
            if (width > 690 * s)
            {
                hint(map.gamepad ? "Stick" : "Drag", "Pan");
                hint(map.gamepad ? "LB / RB" : "Scroll", "Zoom");
            }
            if (width > 850 * s) hint(map.gamepad ? "Y" : "Home", "Locate");
            hint(map.gamepad ? "B" : "M / Esc", "Close");

            if (width > 1080 * s)
            {
                float metres = 10;
                for (float step : {20.f, 50.f, 100.f, 200.f, 500.f, 1000.f, 2000.f, 5000.f, 10000.f})
                    if (step * view.scale <= 110 * s) metres = step;
                const float end = view.max.x - 28 * s;
                const float start = end - metres * view.scale;
                dl->AddLine({start, y}, {end, y}, white, 2);
                for (float tick : {start, end}) dl->AddLine({tick, y - 4 * s}, {tick, y + 4 * s}, white, 2);
                label(dl, {start - 12 * s, y}, distance_text(metres), 13 * s, white, 1.0f);
            }
        }

        void draw_frame(ImDrawList* dl, const View& view, float s, const string& title)
        {
            const Vector2 a = view.min, b = view.max;
            const float h = (map.open ? 52 : 32) * s;
            dl->AddRectFilledMultiColor({a.x, b.y - h * 1.55f}, pixel(b), 0, 0, ink, ink);
            if (!map.open)
            {
                dl->AddRect(pixel(a), pixel(b), IM_COL32(255, 255, 255, 168), 0.0f, 1.5f);
                const Vector2 north = north_marker(view, s);
                if (!target.set || Vector2::Distance(north, edge(view, view.Screen(target.point), 14 * s)) > 24 * s)
                {
                    dl->AddCircleFilled(pixel(north), 11 * s, ink);
                    label(dl, north, "N", 13 * s, white, 0.5f);
                }
                label(dl, {a.x + 12 * s, b.y - 15 * s}, Input::IsGamepadConnected() ? "START   MAP" : "M   MAP", 13 * s, white);
                if (target.set)
                    label(dl, {b.x - 12 * s, b.y - 16 * s}, distance_text(target.distance), 16 * s, gold, 1.0f);
                return;
            }

            dl->AddRectFilledMultiColor(pixel(a), {b.x, a.y + 96 * s}, ink, ink, 0, 0);
            dl->AddRectFilled(pixel(a + Vector2(25, 19) * s), pixel(a + Vector2(29, 54) * s), blue);
            label(dl, a + Vector2(42, 24) * s, "ISLAND MAP", 12 * s, blue);
            label(dl, a + Vector2(41, 44) * s, title, 24 * s, white);
            const Vector2 north(b.x - 42 * s, a.y + 44 * s);
            label(dl, north - Vector2(0, 23) * s, "N", 14 * s, white, 0.5f);
            dl->AddTriangleFilled(pixel(north - Vector2(0, 12) * s), pixel(north + Vector2(-8, 9) * s), pixel(north), white);
            dl->AddTriangleFilled(pixel(north - Vector2(0, 12) * s), pixel(north + Vector2(8, 9) * s), pixel(north), blue);
            if (target.set)
            {
                label(dl, {north.x - 40 * s, a.y + 24 * s}, target.name, 15 * s, gold, 1.0f);
                const string detail = target.route.empty() ? "DIRECT   " : "ROUTE   ";
                label(dl, {north.x - 40 * s, a.y + 45 * s}, detail + distance_text(target.distance), 16 * s, white, 1.0f);
            }

            draw_controls(dl, view, s);
            draw_legend(dl, view, s);
            if (map.crosshair)
            {
                dl->AddCircle(pixel(view.Mid()), 9 * s, white, 0, 2 * s);
                dl->AddCircleFilled(pixel(view.Mid()), 2 * s, white);
            }
        }
    }

    void SetRoadOverlay(bool enabled, float section_metres)
    {
        overlay = {};
        overlay.section_metres = enabled ? max(1.0f, section_metres) : 0.0f;
        atlas.next_scan = 0;
        atlas.roads_key = 0;
        target = {};
    }

    void SetRoadHighlight(const string& road_id, int section, bool highlighted)
    {
        if (section < 0 || overlay.section_metres <= 0) return;
        uint64_t id = 0;
        const char* end = road_id.data() + road_id.size();
        const auto parsed = from_chars(road_id.data(), end, id);
        if (parsed.ec != errc{} || parsed.ptr != end) return;
        if (highlighted) overlay.highlights[id].insert(section);
        else if (const auto it = overlay.highlights.find(id); it != overlay.highlights.end()) it->second.erase(section);
    }

    tuple<string, float, float, float> GetNearestRoad(const Vector3& position)
    {
        refresh_features();
        const Road* nearest = nullptr;
        float arc = 0;
        float best = FLT_MAX;
        for (const Road& road : atlas.roads)
        {
            const Vector2 bound(clamp(position.x, road.min.x, road.max.x), clamp(position.z, road.min.y, road.max.y));
            if (Vector2::DistanceSquared(bound, xz(position)) >= best) continue;
            for (size_t i = 0; i < road.section_ends.size(); ++i)
            {
                const size_t first = i ? road.section_ends[i - 1] : 0;
                Vector3 a = road.Point(first);
                if (overlay.section_metres > 0 && Vector3::Distance(position, a) > sqrtf(best) + overlay.section_metres)
                    continue;
                float distance = float(i) * overlay.section_metres;
                for (size_t j = first + 1; j <= road.section_ends[i]; ++j)
                {
                    const Vector3 b = road.Point(j);
                    const Vector3 ab = b - a;
                    const float length = ab.Length();
                    const float t = clamp(ab.Dot(position - a) / max(0.0001f, ab.LengthSquared()), 0.0f, 1.0f);
                    const float d = Vector3::DistanceSquared(position, a.Lerp(b, t));
                    if (d < best)
                    {
                        nearest = &road;
                        arc = distance + t * length;
                        best = d;
                    }
                    distance += length;
                    a = b;
                }
            }
        }
        if (!nearest) return {};
        return {to_string(nearest->id), arc, sqrtf(best), nearest->width};
    }

    void SetPlaceTagStyle(const string& tag, const string& style, int priority)
    {
        PlaceType type;
        if (style == "hide") type = PlaceTypeCount;
        else if (style == "garage") type = Garage;
        else if (style == "service") type = CarCare;
        else if (style == "tune") type = TuneShop;
        else if (style == "landmark") type = Landmark;
        else if (style == "planned") type = Planned;
        else return;
        atlas.next_scan = 0;
        for (auto& entry : place_styles)
        {
            if (entry.tag != tag) continue;
            entry = {tag, type, priority};
            return;
        }
        place_styles.push_back({tag, type, priority});
    }

    void SetPlaceVisible(const string& entity_name, bool visible)
    {
        overlay.visibility[entity_name] = visible;
        atlas.next_scan = 0;
        if (!visible && target.place_id)
        {
            Entity* e = World::GetEntityById(target.place_id);
            if (e && e->GetObjectName() == entity_name) target = {};
        }
    }

    bool SetWaypoint(const string& entity_name)
    {
        if (entity_name.empty())
        {
            target = {};
            return true;
        }
        refresh_features();
        for (const Place& place : atlas.places)
        {
            Entity* e = World::GetEntityById(place.id);
            if (!e || e->GetObjectName() != entity_name) continue;
            target = {};
            target.set = true;
            target.place_id = place.id;
            target.point = place.point;
            target.name = place.name;
            return true;
        }
        return false;
    }

    bool IsOpen() { return map.open; }

    void HandleInput()
    {
        Entity* focus = player().entity;
        const Vector2 size = hud::get_size();
        if (!focus || size.x < 400 || size.y < 300 || !map_terrain::GetTexture() || (map.open && !Engine::IsFlagSet(EngineMode::Paused)))
        {
            close_map();
            return;
        }
        const bool toggle = Input::GetKeyDown(KeyCode::M) || Input::GetKeyDown(KeyCode::Start);
        if (!map.open)
        {
            if (!toggle || !Engine::IsPlayingUnpaused()) return;
            map.open = true;
            map.gamepad = Input::GetKeyDown(KeyCode::Start);
            map.crosshair = map.gamepad;
            map.center = (map_terrain::GetMin() + map_terrain::GetMax()) * 0.5f;
            map.cursor_visible = Input::GetMouseCursorVisible() || (!Window::IsFullScreen() && Input::GetKey(KeyCode::Click_Right));
            if (!Engine::IsHeadless()) Input::SetMouseCursorVisible(true);
            Engine::SetFlag(EngineMode::Paused, true);
        }
        else if (toggle || Input::GetKeyDown(KeyCode::Esc) || Input::GetKeyDown(KeyCode::Button_East))
        {
            close_map();
        }
        else
        {
            navigate(xz(focus->GetPosition()));
        }
        // The next ImGui frame resets this before polling. Consume even the dismissing click/key.
        Input::SetBlockedByUi(true);
    }

    void Tick(const string& title)
    {
        if (!Engine::IsFlagSet(EngineMode::Playing) || World::IsPlayBooting() ||
            !ImGui::GetCurrentContext() || !ImGui::GetCurrentContext()->WithinFrameScope)
            return;

        map_terrain::Update();
        const auto [focus, driving] = player();
        const Vector2 size = hud::get_size();
        if (!focus || size.x < 400 || size.y < 300 || !map_terrain::GetTexture())
        {
            close_map();
            return;
        }

        refresh_features();
        const Vector2 position = xz(focus->GetPosition());
        Vector2 forward = xz(focus->GetForward()).Normalized();
        if (forward == Vector2::Zero) forward = {0, 1};
        View view = view_for(position);
        if (!map.open && driving) view.up = forward;
        const float s = ui_scale();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        if (!map.open)
            dl->AddRectFilled(pixel(view.min - Vector2(4)), pixel(view.max + Vector2(4)), ink, 4);
        dl->PushClipRect(pixel(view.min), pixel(view.max), false);
        draw_surface(dl, view, s);
        places_and_selection(dl, view, position, s);
        update_route(position);
        draw_guidance(dl, view, position, forward, s);
        draw_frame(dl, view, s, title);
        dl->PopClipRect();
    }

    void Clear()
    {
        close_map();
        atlas = {};
        place_styles.clear();
        overlay = {};
        target = {};
        map_terrain::Clear();
    }
}
