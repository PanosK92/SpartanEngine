/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/Vector3.h"
#include <memory>
#include <string>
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
    std::shared_ptr<RacingLine> ActiveLine();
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
    void SetResultInfo(const std::string& detail);

    bool SetPlayerAutopilot(bool enabled);
    bool ConsumesCarInput();
    bool Reserves(const math::Vector3& position);
}
