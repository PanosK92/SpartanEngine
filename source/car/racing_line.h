/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/vector3.h"
#include <memory>
#include <vector>

namespace spartan
{
    class Entity;

    // a smooth racing path around a closed spline road, or along an open route from a start to a finish, sampled every couple of meters
    // pure geometry, one line is shared by every ai driver racing that road
    class RacingLine
    {
    public:
        struct Point
        {
            math::Vector3 center;         // road centerline on the deck
            math::Vector3 right;          // horizontal, to the right of the direction of travel
            math::Vector3 position;       // racing line
            math::Vector3 line_right;     // horizontal, to the right of the racing line, which crosses the road at an angle
            math::Vector3 direction;      // cached heading along the line
            math::Vector3 segment;        // horizontal vector to the next line point
            float inverse_segment_length_squared = 0.0f;
            float half_width       = 0.0f;
            float room_left        = 0.0f; // from the centerline to the edge of the drivable road on the left, where cars can pass
            float room_right       = 0.0f;
            float offset           = 0.0f; // racing line distance right of the centerline
            float distance         = 0.0f; // arc length along the racing line from the start
            float step             = 0.0f; // racing line length to the next point
            float curvature        = 0.0f; // positive turns right
            float peak_curvature   = 0.0f; // signed peak curvature within a short window, prevents hairpin smearing
            float grade            = 0.0f; // sin(slope) along the line, positive uphill
            float banking          = 0.0f; // -deck_right.y, positive banks a right turn
            float straight_ahead   = 0.0f; // meters of low-curvature track ahead
            float corner_distance  = 0.0f; // meters ahead to next corner apex (0 when inside a corner)
            float corner_direction = 0.0f; // +1 right, -1 left, 0 straight (current or imminent corner)
            bool in_corner         = false;
        };

        // where a position sits relative to the line
        struct Projection
        {
            size_t index        = 0;
            float distance      = 0.0f; // along the line
            float line_error    = 0.0f; // right of the racing line
            float center_offset = 0.0f; // right of the road centerline
        };

        // edge_margin is the room kept between a car's center and the road edge, nullptr when the entity has no usable spline road
        static std::shared_ptr<RacingLine> Build(Entity* spline_entity, float edge_margin = 1.7f);

        // a point of an open line, the line keeps within half_width of the center and uses the rooms only to get by other cars
        struct Sample
        {
            math::Vector3 center;
            float half_width = 0.0f;
            float room_left  = 0.0f;
            float room_right = 0.0f;
        };

        // A closed route repeats the first sample at the end. A live route can be
        // a sprint or a loop. Its samples follow the right-hand traffic lane.
        // roads are the entities whose collision the line needs, the first one is reported as the track
        static std::shared_ptr<RacingLine> BuildRoute(const std::vector<Sample>& samples, const std::vector<uint64_t>& roads, float edge_margin, bool closed = false, bool traffic = false);

        uint64_t GetTrackEntityId() const { return m_road_entity_ids.empty() ? 0 : m_road_entity_ids.front(); }
        const std::vector<uint64_t>& GetRoads() const { return m_road_entity_ids; }
        bool IsClosed() const             { return m_closed; }
        bool HasTraffic() const           { return m_has_traffic; }
        float GetLength() const           { return m_length; }
        size_t GetCount() const           { return m_points.size(); }
        const Point& GetPoint(size_t index) const { return m_points[index]; }

        size_t Wrap(int64_t index) const;
        size_t IndexAt(float distance, float& fraction) const;
        float CurvatureAt(float distance) const;
        float PeakCurvatureAt(float distance) const;
        float GradeAt(float distance) const;
        float BankingAt(float distance) const;
        math::Vector3 DirectionAt(size_t index) const;

        // hint is the index from the previous frame, the search then only looks a little behind and ahead of it
        Projection Project(const math::Vector3& position, size_t hint, bool full_search) const;

        // cars far from the camera still need the road under them, so its collision stays loaded
        void KeepCollisionLoaded() const;
        void RestoreCollisionStreaming() const;

    private:
        // points hold their center and half width, evenly spaced
        void Finish(float edge_margin);
        void BuildLine(float edge_margin);

        std::vector<Point> m_points;
        std::vector<uint64_t> m_road_entity_ids;
        float m_length = 0.0f;
        bool m_closed  = true;
        bool m_has_traffic = false;
    };
}
