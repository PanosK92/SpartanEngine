/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "world_map.h"
#include "map_terrain.h"
#include "hud.h"
#include "imgui.h"
#include "imgui/source/imgui.h"
#include "imgui/source/imgui_internal.h"
#include "../car/car.h"
#include "../core/engine.h"
#include "../core/thread_pool.h"
#include "../core/timer.h"
#include "../core/window.h"
#include "../input/input.h"
#include "../profiling/profiler.h"
#include "../rhi/texture.h"
#include "../world/traffic/road_traffic_world.h"
#include "../world/components/camera.h"
#include "../world/components/terrain.h"
#include "../world/components/traffic.h"
#include "../world/terrain/river_network.h"
#include <array>
#include <charconv>
#include <optional>
#include <span>

namespace spartan::world_map
{
    using namespace std;
    using namespace math;

    namespace
    {
        bool open = false;
        bool owns_pause = false;
        bool cursor_visible = false;

        ImU32 color_of(const Vector4& c) { return ImGui::ColorConvertFloat4ToU32({c.x, c.y, c.z, c.w}); }
        Vector2 xz(const Vector3& p) { return {p.x, p.z}; }
        ImVec2 pixel(Vector2 p) { return {p.x, p.y}; }

        // Screen coordinates include the editor viewport offset.
        struct View
        {
            Vector2 min, max;
            Vector2 center;
            float scale = 0; // pixels per metre
            Vector2 up = {0, 1}; // world XZ direction at the top of the map
            float fade = 0; // fraction of the radius a round map dissolves over, zero for a rectangle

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
        } current_view;

        struct Overlay
        {
            float section_metres = 0;
            unordered_map<uint64_t, set<size_t>> highlights;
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

        struct Footprint
        {
            Vector2 point, side, front;
            float radius;
        };

        struct RoadSource
        {
            Entity* entity;
            uint64_t id, transform, frames;
            float width;
            bool main;
        };

        // Each worker writes its own range. Keep the allocations between scans.
        struct alignas(64) FeatureBatch
        {
            vector<Footprint> buildings;
            vector<RoadSource> roads;
            optional<uint64_t> traffic;
        };

        struct Atlas
        {
            double next_scan = 0;
            uint64_t revision = 0;
            uint64_t roads_key = 0;
            uint64_t traffic_id = 0;
            bool roads_edited = false;
            vector<Road> roads;
            array<FeatureBatch, 16> batches;
            vector<Footprint> nearby_buildings;
            Vector2 building_center;
            float building_extent = 0;
            unique_ptr<road_traffic::Network> edited_network;
        } atlas;

        struct Route
        {
            Vector2 point;
            vector<Vector2> route;
            size_t first = 0;
            float remaining = 0;
            Vector2 origin;
            double next_check = 0;
            float distance = 0;
        } target;

        void add_building(Entity* e, vector<Footprint>& buildings)
        {
            Render* render = e->GetComponent<Render>();
            if (!render || !render->GetMesh() || render->HasInstancing()) return;
            const auto is_roof = [render]()
            {
                const Material* material = render->GetMaterial();
                return material && material->GetObjectName().ends_with("_roof");
            };
            // Most decorative meshes have no body. Only roofs need their bounds.
            const Physics* body = e->GetComponent<Physics>();
            if (!body && !is_roof()) return;

            const auto& bounds = render->GetBoundingBoxMesh();
            const Vector3 size = bounds.GetSize() * e->GetScale();
            if (!size.IsFinite() || size.x < 3 || size.z < 3 || max(size.x, size.z) > 250)
                return;
            if (body)
            {
                if (!body->IsStatic() || body->GetBodyType() == BodyType::Heightfield || body->GetBodyType() == BodyType::Plane) return;
                if (size.y < 2 && !(min(size.x, size.z) >= 10 && size.y > 0.15f) && !is_roof()) return;
            }
            if (e->GetParent() && e->GetParent()->GetComponent<Spline>()) return;
            buildings.push_back({xz(e->GetMatrix() * bounds.GetCenter()), xz(e->GetRight()) * (size.x * 0.5f),
                xz(e->GetForward()) * (size.z * 0.5f), max(size.x, size.z)});
        }

        // Recheck membership and static footprints at low frequency. A spline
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
            atlas.building_extent = 0;

            // Collect the hash inputs on the workers while entity data is hot.
            // Keep footprints in world order without copying the whole island.
            const auto& entities = World::GetEntities();
            auto& batches = atlas.batches;
            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
            {
                for (uint32_t b = first; b < last; ++b)
                {
                    FeatureBatch& batch = batches[b];
                    batch.buildings.clear();
                    batch.traffic.reset();
                    const size_t end = entities.size() * (b + 1) / batches.size();
                    for (size_t i = entities.size() * b / batches.size(); i < end; ++i)
                    {
                        Entity* e = entities[i];
                        if (!e->GetActive()) continue;
                        if (const Spline* spline = e->GetComponent<Spline>())
                        {
                            // The road profile also grades broad patches of ground such as airfields.
                            if (spline->GetMeshEnabled() && !spline->IsAttached() && spline->GetProfile() == SplineProfile::Road &&
                                spline->GetRoadFrames().size() >= 2 && spline->GetRoadWidth() <= 80.0f && !e->HasTag("road_foundation"))
                            {
                                batch.roads.push_back({e, e->GetObjectId(), e->GetTransformRevision(),
                                    spline->GetRoadFramesRevision(), spline->GetRoadWidth(), e->HasTag("main")});
                            }
                            continue;
                        }
                        if (e->GetComponent<Traffic>()) batch.traffic = e->GetObjectId();
                        if (!e->IsTransient()) add_building(e, batch.buildings);
                    }
                }
            }, static_cast<uint32_t>(batches.size()));

            uint64_t traffic_id = 0;
            generated_cache::Hash key;
            key.Add(revision);
            for (const FeatureBatch& batch : batches)
            {
                if (batch.traffic) traffic_id = *batch.traffic;
                for (const RoadSource& road : batch.roads)
                {
                    key.Add(road.id);
                    key.Add(road.transform);
                    key.Add(road.frames);
                    key.Add(road.width);
                    key.Add(road.main);
                }
            }

            // A moved or disabled road can change the map without changing the traffic component.
            if (key.value != atlas.roads_key || traffic_id != atlas.traffic_id)
            {
                atlas.traffic_id = traffic_id;
                atlas.roads_edited = atlas.roads_key != 0;
                atlas.roads_key = key.value;
                atlas.edited_network.reset();
                atlas.roads.clear();
                target.next_check = 0;
                for (const FeatureBatch& batch : batches)
                for (const RoadSource& source : batch.roads)
                {
                    Entity* e = source.entity;
                    const auto& frames = e->GetComponent<Spline>()->GetRoadFrames();
                    Road& road = atlas.roads.emplace_back();
                    road.id = source.id;
                    road.width = source.width * fabsf(e->GetScale().x);
                    road.main = source.main;
                    road.points.reserve(frames.size());
                    road.heights.reserve(frames.size());
                    road.min = road.max = xz(e->GetMatrix() * frames.front().position);
                    for (const auto& frame : frames)
                        road.AddPoint(e->GetMatrix() * frame.position);
                    road.section_ends.push_back(road.points.size() - 1);
                }
            }
            for (FeatureBatch& batch : batches) batch.roads.clear();
        }

        void update_route(Vector2 position, Vector2 destination, float arrival_radius)
        {
            if (target.point != destination)
            {
                target = {};
                target.point = destination;
            }
            target.distance = Vector2::Distance(position, target.point);
            if (target.distance < arrival_radius)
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
            const float gap = open ? 1.2f : 0.6f;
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

        // Dissolve everything drawn since first towards the rim of a round map. Roads and
        // the disc have enough vertices for the blend between them to read as smooth.
        void feather(ImDrawList* dl, const View& view, int first)
        {
            if (view.fade <= 0) return;
            const Vector2 mid = view.Mid();
            const Vector2 size = view.max - view.min;
            const float radius = min(size.x, size.y) * 0.5f;
            const float band = max(1.0f, radius * min(view.fade, 1.0f));
            for (int i = first; i < dl->VtxBuffer.Size; ++i)
            {
                ImDrawVert& vertex = dl->VtxBuffer[i];
                float k = clamp((radius - Vector2::Distance({vertex.pos.x, vertex.pos.y}, mid)) / band, 0.0f, 1.0f);
                k = k * k * (3 - 2 * k);
                const ImU32 alpha = static_cast<ImU32>(((vertex.col >> IM_COL32_A_SHIFT) & 0xFF) * k + 0.5f);
                vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
            }
        }

        // The sea, or the relief when there is a texture, under a round map. Its rings give
        // feather() vertices to blend between.
        void draw_disc(ImDrawList* dl, const View& view, RHI_Texture* texture, const Vector2& inset, ImU32 tint)
        {
            constexpr int rings = 14, sides = 64;
            const Vector2 low = map_terrain::GetMin();
            const Vector2 span = map_terrain::GetMax() - low;
            const Vector2 size = view.max - view.min;
            const float radius = min(size.x, size.y) * 0.5f;
            const ImVec2 solid = ImGui::GetFontTexUvWhitePixel();
            if (texture) dl->PushTexture(ImTextureRef(reinterpret_cast<ImTextureID>(texture)));
            dl->PrimReserve(rings * sides * 6, (rings + 1) * (sides + 1));
            const unsigned int base = dl->_VtxCurrentIdx;
            for (int ring = 0; ring <= rings; ++ring)
            for (int side = 0; side <= sides; ++side)
            {
                const float angle = side * 6.2831853f / sides;
                const Vector2 point = view.Mid() + Vector2(cosf(angle), sinf(angle)) * (radius * ring / rings);
                const Vector2 world = view.WorldPoint(point) - low;
                const ImVec2 relief(clamp(world.x / span.x, inset.x, 1 - inset.x), clamp(world.y / span.y, inset.y, 1 - inset.y));
                dl->PrimWriteVtx(pixel(point), texture ? relief : solid, tint);
            }
            for (int ring = 0; ring < rings; ++ring)
            for (int side = 0; side < sides; ++side)
            {
                const unsigned int a = base + ring * (sides + 1) + side, b = a + sides + 1;
                for (const unsigned int index : {a, b, b + 1, a, b + 1, a + 1})
                    dl->PrimWriteIdx(static_cast<ImDrawIdx>(index));
            }
            if (texture) dl->PopTexture();
        }

        void draw_rivers(ImDrawList* dl, const View& view, float s, ImU32 tint)
        {
            const Terrain* terrain = Terrain::FindActive();
            const shared_ptr<const RiverNetwork> network = terrain ? terrain->GetRiverNetwork() : nullptr;
            if (!network || !terrain->GetEntity())
            {
                return;
            }

            // a few pixels between points are enough, the courses hold one every five metres
            const Vector3 origin = terrain->GetEntity()->GetPosition();
            const float spacing  = max(3.0f * s, 1.5f) / max(view.scale, 1e-5f);
            for (const RiverNetwork::River& river : network->GetRivers())
            {
                const auto& points = river.points;
                auto on_map = [&](size_t i)
                {
                    return view.Screen({ points[i].position.x + origin.x, points[i].position.z + origin.z });
                };
                size_t from        = 0;
                Vector2 previous   = on_map(0);
                for (size_t i = 1; i < points.size(); ++i)
                {
                    if (points[i].distance - points[from].distance < spacing && i + 1 < points.size())
                    {
                        continue;
                    }
                    const Vector2 next = on_map(i);
                    const float width  = max(points[i].radius * 2.0f * view.scale, 2.4f * s);
                    if (view.Inside(previous, -width) || view.Inside(next, -width))
                    {
                        dl->AddLine(pixel(previous), pixel(next), tint, width);
                        dl->AddCircleFilled(pixel(next), width * 0.5f, tint, 8);
                    }
                    previous = next;
                    from     = i;
                }
            }
        }

        void draw_surface(ImDrawList* dl, const View& view, float s, const Palette& colors)
        {
            const Vector2 low = map_terrain::GetMin();
            const Vector2 high = map_terrain::GetMax();
            RHI_Texture* texture = map_terrain::GetTexture();
            const float u = 0.5f / texture->GetWidth(), v = 0.5f / texture->GetHeight();
            if (view.fade > 0)
            {
                draw_disc(dl, view, nullptr, {}, color_of(colors.ocean));
                draw_disc(dl, view, texture, {u, v}, color_of(colors.terrain));
            }
            else
            {
                dl->AddRectFilled(pixel(view.min), pixel(view.max), color_of(colors.ocean));
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(texture),
                    pixel(view.Screen({low.x, high.y})), pixel(view.Screen(high)),
                    pixel(view.Screen({high.x, low.y})), pixel(view.Screen(low)),
                    {u, 1 - v}, {1 - u, 1 - v}, {1 - u, v}, {u, v}, color_of(colors.terrain));
            }

            if (view.scale > 0.09f)
            {
                // A rotating minimap stays within a square of half its diagonal.
                // Keep a margin so normal driving can reuse candidates between scans.
                const float radius = (view.max - view.min).Length() * (0.5f / view.scale);
                const Vector2 moved = view.center - atlas.building_center;
                if (max(abs(moved.x), abs(moved.y)) + radius >= atlas.building_extent)
                {
                    atlas.building_center = view.center;
                    atlas.building_extent = radius + 64.0f;
                    atlas.nearby_buildings.clear();
                    for (const FeatureBatch& batch : atlas.batches)
                    for (const Footprint& house : batch.buildings)
                    {
                        const Vector2 d = house.point - view.center;
                        // Inside() pads both screen axes. Cover their rotated corners too.
                        if (max(abs(d.x), abs(d.y)) <= atlas.building_extent + 1.415f * house.radius)
                            atlas.nearby_buildings.push_back(house);
                    }
                }
                for (const Footprint& house : atlas.nearby_buildings)
                {
                    if (house.radius * view.scale < 1.5f || !view.Inside(view.Screen(house.point), -house.radius * view.scale)) continue;
                    const auto a = pixel(view.Screen(house.point - house.side + house.front));
                    const auto b = pixel(view.Screen(house.point + house.side + house.front));
                    const auto c = pixel(view.Screen(house.point + house.side - house.front));
                    const auto d = pixel(view.Screen(house.point - house.side - house.front));
                    dl->AddQuadFilled(a, b, c, d, color_of(colors.building));
                    dl->AddQuad(a, b, c, d, color_of(colors.outline));
                }
            }

            // under the roads, the bridges stay readable
            draw_rivers(dl, view, s, color_of(colors.river));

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
                    path(dl, view, road.points, w, road.main ? color_of(colors.main) : color_of(colors.road));
                    continue;
                }
                path(dl, view, road.points, w, color_of(colors.muted));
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
                        max(w, 2.55f * s), color_of(colors.highlight));
                }
            }
        }

        bool can_draw()
        {
            return ImGui::GetCurrentContext() && ImGui::GetCurrentContext()->WithinFrameScope && !World::IsPlayBooting();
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

    bool IsOpen() { return open; }

    void SetOpen(bool enabled, bool pause)
    {
        if (enabled == open) return;
        if (enabled)
        {
            if (!Engine::IsPlayingUnpaused()) return;
            owns_pause = pause;
            cursor_visible = Input::GetMouseCursorVisible() || (!Window::IsFullScreen() && Input::GetKey(KeyCode::Click_Right));
        }
        if (!Engine::IsHeadless()) Input::SetMouseCursorVisible(enabled || cursor_visible);
        // A live overlay takes the cursor and input, never an unrelated pause.
        if (owns_pause) Engine::SetFlag(EngineMode::Paused, enabled);
        if (!enabled) owns_pause = false;
        open = enabled;
    }

    tuple<Entity*, bool> GetFocus()
    {
        if (!Engine::IsFlagSet(EngineMode::Playing) || World::IsPlayBooting() || World::GetActiveCameraOverride())
            return {};
        if (Car* car = Car::GetViewed())
            return {car->IsCinematic() || car->IsCameraScripted() ? nullptr : car->GetRootEntity(), true};
        Camera* camera = World::GetGameplayCamera();
        return {camera ? camera->GetEntity() : nullptr, false};
    }

    tuple<float, float, float, float> GetBounds()
    {
        if (!can_draw()) return {};
        map_terrain::Update();
        if (!map_terrain::GetTexture()) return {};
        const Vector2 low = map_terrain::GetMin();
        const Vector2 high = map_terrain::GetMax();
        return {low.x, low.y, high.x, high.y};
    }

    bool DrawSurface(const Vector4& rect, const Vector2& center, const Vector2& direction, float scale, float s, const Palette& colors, float fade)
    {
        if (!can_draw() || !map_terrain::GetTexture() || !(scale > 0 && s > 0 && rect.z > 0 && rect.w > 0)) return false;
        const Vector2 up = direction.Normalized();
        if (up == Vector2::Zero || !up.IsFinite()) return false;

        SP_PROFILE_CPU();
        refresh_features();
        const Vector2 corner = hud::get_origin() + Vector2(rect.x, rect.y);
        current_view = {corner, corner + Vector2(rect.z, rect.w), center, scale, up, max(0.0f, fade)};
        ImDrawList* dl = gui::game_draw_list();
        dl->PushClipRect(pixel(current_view.min), pixel(current_view.max), false);
        const int first = dl->VtxBuffer.Size;
        draw_surface(dl, current_view, s, colors);
        feather(dl, current_view, first);
        dl->PopClipRect();
        return true;
    }

    tuple<float, float> Project(float x, float z)
    {
        const Vector2 point = current_view.Screen({x, z}) - hud::get_origin();
        return {point.x, point.y};
    }

    tuple<float, float> Unproject(float x, float y)
    {
        if (current_view.scale <= 0) return {};
        const Vector2 point = current_view.WorldPoint(hud::get_origin() + Vector2(x, y));
        return {point.x, point.y};
    }

    tuple<float, bool> DrawRoute(const Vector2& position, const Vector2& destination, float arrival_radius, float s, const Vector4& color)
    {
        const View& view = current_view;
        if (!can_draw() || view.scale <= 0 || !(s > 0)) return {};
        update_route(position, destination, arrival_radius);
        ImDrawList* dl = gui::game_draw_list();
        dl->PushClipRect(pixel(view.min), pixel(view.max), false);
        const int first = dl->VtxBuffer.Size;
        const Vector2 player_pos = view.Screen(position);
        const Vector2 finish = view.Screen(destination);
        const ImU32 tint = color_of(color);
        // Dots cover just the off-road gaps. A disconnected waypoint gets a bearing only.
        auto dots = [&](Vector2 from, Vector2 to)
        {
            const float length = Vector2::Distance(from, to);
            if (length < 1) return;
            const Vector2 dir = (to - from) / length;
            const float nearest = Vector2::Distance(from, view.Mid());
            const float diagonal = (view.max - view.min).Length();
            for (float d = max(0.0f, nearest - diagonal); d < min(length, nearest + diagonal); d += 10 * s)
                dl->AddCircleFilled(pixel(from + dir * d), 1.85f * s, tint);
        };
        if (!target.route.empty())
        {
            path(dl, view, span<const Vector2>(target.route).subspan(target.first), 5 * s, tint);
            dots(player_pos, view.Screen(target.route[target.first]));
            dots(view.Screen(target.route.back()), finish);
        }
        else
        {
            dots(player_pos, finish);
        }

        feather(dl, view, first);
        dl->PopClipRect();
        return {target.distance, !target.route.empty()};
    }

    void Clear()
    {
        SetOpen(false);
        current_view = {};
        atlas = {};
        overlay = {};
        target = {};
        map_terrain::Clear();
    }
}
