/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../../car/ai_driver.h"
#include "../../math/vector3.h"
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace spartan
{
    class Entity;
    class Car;
    class RacingLine;
    namespace road_traffic { class Network; }
}

namespace spartan::road_race
{
    // Markers are ordered children of the course, in world coordinates.
    std::shared_ptr<RacingLine> BuildCourse(const road_traffic::Network& roads,
        const std::vector<math::Vector3>& markers, bool circuit, bool traffic);
    void Tick(float dt);
    void Clear();
    float Preview(Entity* course);
    // The road a course takes, thinned out to at most count points, for a drawing of it.
    // Returns the timed length of one lap or run, 0 while the roads are not ready.
    float GetCourse(Entity* course, size_t count, std::vector<math::Vector3>& points, bool& closed);
    std::shared_ptr<RacingLine> ActiveLine();

    // Start and sprint runoff distances are shared with the editor preview.
    void SetCourseMargins(float start, float runoff);
    struct GridEntry
    {
        float setback = 0;
        float lateral = 0;
        std::string model; // empty uses the player's car
        math::Vector3 paint{1.f, 1.f, 1.f};
        AiDriverSettings driver;
    };

    struct Settings
    {
        std::vector<GridEntry> grid; // first entry is the player
        int laps = 1;
        float countdown = 0;
        float min_length = 0;
        float gate_spacing = 0;
        float min_grid_half_width = 0;
        float closure_radius = 0;
        float closure_length = 0; // live traffic, measured from the start of the line
        float closure_seconds = 0;
        float rain = -1; // negative leaves weather untouched
        float wetness = 0;
        float puddles = 0;
    };

    struct Status
    {
        std::string phase, name, detail;
        float clock, time, start, finish;
        int place, drivers, lap, laps, gate, gates;
        float bearing = 0;
        float distance = 0;
    };

    Entity* GetStartCar();
    void HoldInput();
    bool Begin(Entity* course, const Settings& settings);
    bool GetStatus(Status& out);
    void Leave(bool go_home);
    bool Recover();
    // Transient visuals created while idle last until play stops. Session markers
    // are removed on all exit paths, including loss of the player car.
    Entity* CreateMarker();
    std::tuple<math::Vector3, math::Vector3, float> GetGate(int gate);
    std::tuple<math::Vector3, math::Vector3, math::Vector3, float, float> Sample(float distance);

    // Grid order is stable for a session, with the occupied player car first.
    std::vector<Car*> GetField();
    bool HasFinished();

    // The decimal entity ID is lossless in scripts, even for 64-bit world IDs.
    struct Result
    {
        std::string id;
        int place;
        float time; // seconds
    };
    // Available once per finish, even after dismissal, until the next race or Clear().
    bool ConsumeResult(Result& out);
    // Optional game-supplied details on the event and finish cards (up to two lines).
    void SetEventInfo(const std::string& id, const std::string& detail);
    std::string GetEventInfo(const std::string& id);
    void SetResultInfo(const std::string& detail);

    bool SetPlayerAutopilot(bool enabled);
    bool ConsumesCarInput();
    bool Reserves(const math::Vector3& position);
}
