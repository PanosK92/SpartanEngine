// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "road_guardrail.h"
#include "../components/spline_road_surface.h"

// Everything retroreflective that a road carries besides its guardrail: studs in the lane lines, delineator
// posts and bend chevrons. A new road gets them from its shape alone, nothing is placed by hand.
namespace spartan::road_markers
{
    using namespace math;
    using namespace road_guardrail;
    using Instances = std::array<std::vector<Matrix>, ModuleCount>;

    inline bool IsLens(Module module) { return module == Reflector || module == TerminalFace || module == Stud || module == DelineatorLens || module == ChevronFace || module == BoardFace || module == BendLeft || module == BendRight; }

    inline void Place(const Path& road, const std::vector<size_t>& junctions, const std::vector<Run>& runs, bool painted, Instances& instances)
    {
        const float length = road.Length();
        if (length < minimum_run) return;
        const Terrain* terrain = Terrain::FindActive();

        // built-up streets have sidewalks and lamps, the rules leave these markers to the open road
        auto open_road = [&](const Station& s)
        {
            if (s.sidewalk > .25f || s.distance < 6 || length-s.distance < 6) return false;
            for (size_t j : junctions)
                if (j < road.stations.size() && std::abs(s.distance-road.stations[j].distance) < std::max(22.0f, s.half_width*3.0f)) return false;
            return true;
        };
        auto guarded = [&](float side, float d)
        {
            return std::any_of(runs.begin(), runs.end(), [&](const Run& run) { return run.side == side && d > run.start-4 && d < run.end+4; });
        };
        // Plumb furniture beside the pavement, false where a building or the slope of a cutting has the place.
        auto stand = [&](const Station& s, float side, float clearance, Vector3& position)
        {
            position = s.center+s.right*side*(s.half_width+clearance);
            if (street_fit::fronts.Near(position)) return false;
            float ground = 0;
            if (terrain && terrain->SampleHeight(position.x, position.z, ground))
            {
                if (ground-position.y > 1.0f) return false;
                position.y = std::max(position.y, ground);
            }
            return true;
        };
        auto flat = [](Vector3 v)
        {
            v.y = 0;
            return v.LengthSquared() > .0001f ? v.Normalized() : Vector3::Forward;
        };
        // Local X points away from the road and -Z at the drivers who have it on their right, on both sides.
        // Signs stand 5 degrees off square, or their smooth face mirrors the headlamps back at the driver.
        constexpr float off_square = 0.087f;
        auto upright = [&](const Station& s, float side, float clearance, std::initializer_list<Module> parts, float turn = 0)
        {
            Vector3 position;
            if (!stand(s, side, clearance, position)) return;
            const Matrix transform(position, Quaternion::FromLookRotation((flat(s.forward)-flat(s.right)*turn).Normalized()*side), Vector3::One);
            for (Module part : parts) instances[part].push_back(transform);
        };
        // Studs stand in the 6 m gaps of the 3 m dashes, which repeat every 9 m. Every second gap on a two lane
        // road, every gap on roads of 10 m or wider and on bends under 450 m radius, UK Traffic Signs Manual ch. 5.
        if (painted)
        {
            const float end = road.stations.back().frame_distance;
            for (int gap = 0; gap*9.0f+6.0f < end; ++gap)
            {
                const Station s = road.SampleFrame(gap*9.0f+6.0f);
                const float width = s.half_width*2;
                if (width < 6.0f || !open_road(s)) continue;
                if (gap%2 && width < 10.0f && road.Radius(s.distance) >= 450.0f) continue;
                auto stud = [&](float lateral)
                {
                    const Vector3 p = s.center+s.right*lateral;
                    instances[Stud].emplace_back(s.right.x,s.right.y,s.right.z,0.0f,s.up.x,s.up.y,s.up.z,0.0f,
                        s.forward.x,s.forward.y,s.forward.z,0.0f,p.x,p.y,p.z,1.0f);
                };
                stud(0);
                if (road_cross_section::FourLanes(width))
                {
                    const float divider = road_cross_section::DividerOffset(road_cross_section::main_width)*width/road_cross_section::main_width;
                    stud(-divider);
                    stud(divider);
                }
            }
        }

        // Delineators stand in pairs. Behind a guardrail its own reflectors take over.
        for (float d = 8; d < length-8; d = road.NextMarker(d))
        {
            const Station s = road.Sample(d);
            if (s.half_width < 2.4f || !open_road(s)) continue;
            for (float side : {-1.0f, 1.0f})
                if (!guarded(side, d)) upright(s, side, .9f, {Delineator, DelineatorLens});
        }

        // Chevrons on the outside of a bend that is tight and long enough to surprise, Greek OMOE. Over 30 m
        // radius a row of 60 cm squares about 35 m apart, never fewer than three. A tighter bend gets one 240 cm
        // board for each direction, where the driver looks before turning in.
        struct Bend { float start, end, turn, sharpest; };
        std::vector<Bend> bends;
        constexpr float tight = 1.0f/90.0f, step = 2.0f;
        for (float d = 0; d < length;)
        {
            const float first = road.Curvature(d);
            if (std::abs(first) < tight)
            {
                d += step;
                continue;
            }
            const float turn = first > 0 ? 1.0f : -1.0f;
            const float start = d;
            float heading = 0, sharpest = 0;
            for (float curvature = first; d < length && curvature*turn >= tight; d += step, curvature = road.Curvature(d))
            {
                heading += std::abs(curvature)*step;
                sharpest = std::max(sharpest, std::abs(curvature));
            }
            if (heading >= .6f) bends.push_back({start, std::min(d, length), turn, sharpest});
        }

        // A bend is announced 150 to 250 m ahead, Vienna Convention annex 1. Closer when a junction or the start
        // of the road leaves no choice, and only once for a string of bends.
        for (size_t i = 0; i < bends.size(); ++i)
        for (float travel : {1.0f, -1.0f})
        {
            const float entry = travel > 0 ? bends[i].start : bends[i].end;
            const bool first = travel > 0 ? i == 0 : i+1 == bends.size();
            const float previous = first ? 1e6f : travel > 0 ? entry-bends[i-1].end : bends[i+1].start-entry;
            if (previous < 200.0f) continue;
            for (float ahead = 150.0f; ahead >= 70.0f; ahead = ahead >= 150.0f && ahead < 250.0f ? ahead+10.0f : ahead >= 250.0f ? 140.0f : ahead-10.0f)
            {
                const float at = entry-travel*ahead;
                if (at < 0 || at > length || ahead+30.0f > previous) continue;
                const Station s = road.Sample(at);
                if (s.half_width < 2.4f || !open_road(s)) continue;
                const size_t before = instances[WarningPost].size();
                upright(s, travel, guarded(travel, at) ? 1.8f : 1.05f, {WarningPost, bends[i].turn*travel > 0 ? BendRight : BendLeft}, off_square*travel);
                if (instances[WarningPost].size() > before) break;
            }
        }

        for (const auto& [start, end, turn, sharpest] : bends)
        {
            const float side = -turn;
            if (sharpest > 1.0f/30.0f)
            {
                for (float travel : {1.0f, -1.0f})
                {
                    const float entry = travel > 0 ? start : end;
                    const Station from = road.Sample(entry-travel*25.0f);
                    // the line of sight down the approach meets the outer edge about here
                    const float radius = 1.0f/sharpest;
                    const float arc = std::min(std::acos(radius/(radius+from.half_width+1.0f))*radius+6.0f, (end-start)*.6f);
                    const Station s = road.Sample(entry+travel*arc);
                    Vector3 position;
                    if (s.half_width < 2.4f || !open_road(s) || !stand(s, side, guarded(side, s.distance) ? 1.8f : 1.5f, position)) continue;
                    const float way = turn*travel;
                    const Vector3 sight = flat(position-from.center);
                    const Vector3 view = (sight-Vector3::Up.Cross(sight)*(off_square*way)).Normalized();
                    const Vector3 right = Vector3::Up.Cross(view);
                    instances[BoardPost].emplace_back(right.x,right.y,right.z,0.0f,0.0f,1.0f,0.0f,0.0f,view.x,view.y,view.z,0.0f,position.x,position.y,position.z,1.0f);
                    // the arrows point right, half a turn about the middle of the board points them left
                    constexpr float board_centre = 1.35f;
                    const float lift = way > 0 ? 0.0f : board_centre*2;
                    instances[BoardFace].emplace_back(right.x*way,right.y*way,right.z*way,0.0f,0.0f,way,0.0f,0.0f,view.x,view.y,view.z,0.0f,
                        position.x,position.y+lift,position.z,1.0f);
                }
                continue;
            }
            const int count = std::max(3, static_cast<int>(std::round((end-start)/35.0f))+1);
            for (int i = 0; i < count; ++i)
            {
                const Station s = road.Sample(start+(end-start)*i/(count-1));
                if (s.half_width >= 2.4f && open_road(s)) upright(s, side, guarded(side, s.distance) ? 1.6f : 1.2f, {ChevronPost, ChevronFace}, off_square*side);
            }
        }
    }
}