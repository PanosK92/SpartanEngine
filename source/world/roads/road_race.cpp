/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "road_race.h"
#include <optional>
#include <unordered_map>
#include "../world.h"
#include "../entity.h"
#include "../traffic/road_traffic_world.h"
#include "../environment/environment.h"
#include "../environment/weather.h"
#include "../components/physics.h"
#include "../../car/car.h"
#include "../../car/car_physics.h"
#include "../../car/car_presets.h"
#include "../../car/ai_driver.h"
#include "../../car/racing_line.h"
#include "../../core/engine.h"
#include "../../rendering/renderer.h"

namespace spartan::road_race
{
    using namespace std;
    using namespace math;

    namespace
    {
        float start_offset = 0;
        float sprint_runoff = 0;
        enum class Phase { Idle, Grid, Running, Results };

        struct Entrant
        {
            Car* car = nullptr;
            Vector3 previous;
            size_t next = 0;
            float progress = 0;
            float time = -1;
            uint32_t resets_at_gate = 0;
            float gate_time = 0;
        };

        struct Session
        {
            Phase phase = Phase::Idle;
            shared_ptr<RacingLine> line;
            vector<Entrant> field;
            vector<size_t> gates;
            vector<uint64_t> props;
            vector<uint64_t> pinned;
            unordered_map<uint64_t, vector<Vector3>> closure;
            bool live_traffic = false;
            float previous_rain = -1.0f;
            float previous_wetness = 0.0f;
            float previous_puddles = 0.0f;
            Vector3 home;
            Quaternion orientation;
            string id;
            string name;
            string result_info;
            float clock = 0;
            float finish = 0;
            int laps = 1;
            int place = 0;
            bool telemetry = false;
            bool brake_reverse = false;
            bool autopilot = false;
            float start = 0;
            float closure_radius = 0;
            float closure_seconds = 0;
            AiDriverSettings player_driver;
        };
        Session race;
        // The script ticks before the race. Keep a finish available across restore().
        optional<Result> pending_result;
        unordered_map<string, string> event_info;
        vector<uint64_t> beacons;
        // Preserve the frame that dismisses a prompt through the next car input poll.
        bool consumed = false;
        bool held = false;
        shared_ptr<const road_traffic::Network> network;
        uint64_t revision = 0;
        vector<Vector3> preview_markers;
        shared_ptr<RacingLine> preview;
        uint64_t preview_revision = 0;
        int preview_flags = -1;

        vector<Vector3> anchors(Entity* course)
        {
            vector<Vector3> result;
            for (Entity* child : course->GetChildren())
                if (child->HasTag("race_point"))
                    result.push_back(child->GetPosition());
            return result;
        }

        shared_ptr<RacingLine> compile(Entity* course, const vector<Vector3>& points)
        {
            if (Spline::HasPendingRoadWork())
                return nullptr;
            if (!network || revision != Spline::GetRoadNetworkRevision())
            {
                network = road_traffic::GetVehicleNetwork();
                revision = Spline::GetRoadNetworkRevision();
            }
            return BuildCourse(*network, points, course->HasTag("race_circuit"), course->HasTag("race_live"));
        }

        void remove(vector<uint64_t>& ids)
        {
            for (uint64_t id : ids)
                if (Entity* entity = World::GetEntityById(id))
                    World::RemoveEntity(entity);
            ids.clear();
        }

        bool alive(Car* car)
        {
            const auto& cars = Car::GetAll();
            return car && find(cars.begin(), cars.end(), car) != cars.end() && car->GetRootEntity();
        }

        void release(Car* car)
        {
            car->SetBrake(0);
            car->SetHandbrake(0);
            car->SetExternallyControlled(false);
        }

        void restore(bool go_home)
        {
            if (race.field.empty())
                return;
            Car* player = race.field.front().car;
            if (alive(player))
            {
                if (auto* driver = player->GetAiDriver(); driver && driver->GetLine() == race.line)
                    player->SetAiDriver(nullptr);
                if (race.phase == Phase::Grid)
                    release(player);
                player->SetShowTelemetry(race.telemetry);
                if (Physics* body = player->GetRootEntity()->GetComponent<Physics>())
                    CarPhysics::Get(*body).SetVehicleBrakeReverseEnabled(race.brake_reverse);
                if (go_home)
                    player->PlaceRootAt(race.home, race.orientation);
            }
            for (size_t i = 1; i < race.field.size(); ++i)
                if (alive(race.field[i].car))
                    race.field[i].car->Destroy();
            if (race.previous_rain >= 0.0f)
            {
                Environment::SetRain(race.previous_rain);
                Weather::SetWetness(race.previous_wetness, race.previous_puddles);
            }
            remove(race.props);
            for (uint64_t id : race.pinned)
                if (Entity* road = World::GetEntityById(id))
                    if (Physics* body = road->GetComponent<Physics>())
                        body->SetDistanceStreaming(true);

            SP_LOG_INFO("Road race restored: %s", race.name.c_str());
            race = {};
        }

        size_t index_at(float distance)
        {
            float fraction;
            return race.line->IndexAt(distance, fraction);
        }

        void build_gates(float spacing)
        {
            const float length = race.finish - race.start;
            const int count = max(2, static_cast<int>(ceilf(length / spacing)));
            for (int i = 1; i <= count; ++i)
            {
                const float d = race.line->IsClosed() && i == count ? race.start : race.start + length * i / count;
                race.gates.push_back(index_at(d));
            }
        }

        uint64_t cell(float x, float z)
        {
            const float width = 2.0f * race.closure_radius;
            return (uint64_t(uint32_t(int32_t(floorf(x / width)))) << 32) | uint32_t(int32_t(floorf(z / width)));
        }

        bool recover(Entrant& entry)
        {
            const size_t gate = entry.next % race.gates.size();
            const size_t index = gate ? race.gates[gate-1] : index_at(race.start);
            const auto& p = race.line->GetPoint(index);
            auto* driver = entry.car->GetAiDriver();
            if ((race.live_traffic || driver) && !AiDriver::IsRecoveryClear(entry.car, driver ? p.position : p.center))
                return false;
            if (driver)
            {
                for (auto& other : race.field)
                    if (other.car != entry.car && alive(other.car) &&
                        Vector3::DistanceSquared(other.car->GetRootEntity()->GetPosition(), p.position) < 20.f * 20.f)
                        return false;
                driver->RecoverAt(index);
                entry.resets_at_gate = driver->GetStats().resets;
            }
            else
            {
                entry.car->PlaceAt(p.center, Quaternion::FromLookRotation(race.line->DirectionAt(index)));
            }
            entry.previous = entry.car->GetRootEntity()->GetPosition();
            entry.gate_time = 0;
            return true;
        }

        void progress(Entrant& entry, float dt)
        {
            if (entry.time >= 0 || !entry.car)
                return;
            // Local AI recovery can repeatedly place a car beside the same
            // obstruction. Retry the sector from its last validated gate.
            auto* driver = entry.car->GetAiDriver();
            // A driver waiting for a gap in live traffic has not missed a gate.
            const bool queued = race.live_traffic && driver && !driver->IsFinished()
                && driver->GetStats().following && driver->GetStats().speed_kmh < 20.0f;
            if (!queued)
                entry.gate_time += dt;
            if (driver && (driver->GetStats().resets >= entry.resets_at_gate + 2 || entry.gate_time > 45) && recover(entry))
                return;
            const Vector3 pos = entry.car->GetRootEntity()->GetPosition();
            const size_t index = race.gates[entry.next % race.gates.size()];
            const auto& gate = race.line->GetPoint(index);
            const Vector3 normal = race.line->DirectionAt(index);
            const float before = (entry.previous - gate.center).Dot(normal);
            const float after = (pos - gate.center).Dot(normal);
            // Swept finite gates, in order. Teleports and adjacent decks cannot score.
            if (before < 0 && after >= 0 && Vector3::Distance(entry.previous, pos) < 40)
            {
                const float t = -before / (after - before);
                const Vector3 cross = Vector3::Lerp(entry.previous, pos, t) - gate.center;
                const float across = cross.Dot(gate.right);
                if (across > -gate.room_left - 2 && across < gate.room_right + 2 && fabsf(cross.y) < 5)
                {
                    ++entry.next;
                    entry.gate_time = 0;
                    entry.resets_at_gate = driver ? driver->GetStats().resets : 0;
                    if (entry.next == race.gates.size() * race.laps)
                        entry.time = race.clock - dt * (1-t);
                }
            }
            entry.previous = pos;
            const auto& next = race.line->GetPoint(race.gates[entry.next % race.gates.size()]);
            entry.progress = float(entry.next) - min(.99f, Vector3::Distance(pos, next.center) / 500.f);
        }

        void run(Car* player, float dt)
        {
            race.clock += dt;
            if (race.phase == Phase::Grid)
            {
                if (race.clock < 0)
                    return;
                for (auto& driver : race.field)
                {
                    if (!alive(driver.car))
                    {
                        restore(true);
                        return;
                    }
                    driver.previous = driver.car->GetRootEntity()->GetPosition();
                    if (auto* ai = driver.car->GetAiDriver())
                        ai->SetGridWaiting(false);
                }
                release(player);
                CarPhysics::Get(*player->GetRootEntity()->GetComponent<Physics>()).SetVehicleBrakeReverseEnabled(race.brake_reverse);
                race.phase = Phase::Running;
                // Possess after releasing the grid hold so handback restores normal player input.
                if (race.autopilot)
                    SetPlayerAutopilot(true);
                SP_LOG_INFO("Road race started: %s", race.name.c_str());
            }

            auto& me = race.field.front();
            const auto cars = Car::GetAll();
            for (auto& driver : race.field)
            {
                if (find(cars.begin(), cars.end(), driver.car) == cars.end() || !driver.car->GetRootEntity())
                {
                    restore(true);
                    return;
                }
                progress(driver, dt);
            }
            race.place = 1;
            for (size_t i = 1; i < race.field.size(); ++i)
            {
                const auto& other = race.field[i];
                if (other.time >= 0 ? (me.time < 0 || other.time < me.time) : (me.time < 0 && other.progress > me.progress))
                    ++race.place;
            }
            if (me.time >= 0)
            {
                race.phase = Phase::Results;
                pending_result = Result{race.id, race.place, me.time};
                SP_LOG_INFO("Road race finished: %s, place %d, %.2f s", race.name.c_str(), race.place, me.time);
            }
        }
    }

    void SetCourseMargins(float start, float runoff)
    {
        start_offset = max(0.f, start);
        sprint_runoff = max(0.f, runoff);
    }

    Entity* GetStartCar()
    {
        if (race.phase != Phase::Idle || !Engine::IsPlayingUnpaused() || World::IsLoadingFromFile() || World::GetActiveCameraOverride())
            return nullptr;
        Car* car = Car::GetPlayerCar();
        return car && car->IsOccupied() && !car->IsExternallyControlled() ? car->GetRootEntity() : nullptr;
    }

    void HoldInput() { held = true; }

    bool Begin(Entity* course, const Settings& settings)
    {
        Entity* root = GetStartCar();
        if (!root || !root->GetComponent<Physics>() || !course || !course->GetActive() ||
            settings.grid.empty() || settings.laps < 1 || !(settings.gate_spacing >= 1.0f))
            return false;
        Car* car = Car::GetPlayerCar();
        auto line = compile(course, anchors(course));
        if (!line || !car->GetDefinition() || line->GetLength() < settings.min_length ||
            line->GetLength() <= start_offset + (line->IsClosed() ? 0.f : sprint_runoff))
            return false;

        // Resolve all requested models before moving the player or reserving roads.
        vector<string> files;
        for (const GridEntry& entry : settings.grid)
        {
            if (entry.setback < 0 || entry.setback > start_offset)
                return false;
            if (entry.model.empty())
            {
                files.push_back(car->GetDefinition()->file_path);
                continue;
            }
            const auto& registry = ::car::preset_registry;
            const auto model = find_if(registry.begin(), registry.end(), [&](const auto& preset)
            {
                return preset.definition && preset.definition->name == entry.model;
            });
            if (model == registry.end())
            {
                SP_LOG_WARNING("Unknown race car '%s'", entry.model.c_str());
                return false;
            }
            files.push_back(model->definition->file_path);
        }

        race.line = line;
        race.id = to_string(course->GetObjectId());
        race.name = course->GetObjectName();
        race.home = root->GetPosition();
        race.orientation = root->GetRotation();
        race.laps = line->IsClosed() ? settings.laps : 1;
        race.start = start_offset;
        race.finish = line->GetLength() + (line->IsClosed() ? start_offset : -sprint_runoff);
        race.player_driver = settings.grid.front().driver;
        race.telemetry = car->GetShowTelemetry();
        car->SetShowTelemetry(false);
        auto& controls = CarPhysics::Get(*root->GetComponent<Physics>());
        race.brake_reverse = controls.GetVehicleBrakeReverseEnabled();
        controls.SetVehicleBrakeReverseEnabled(false);
        race.field.push_back({car});
        race.phase = Phase::Grid;
        race.clock = -max(0.f, settings.countdown);
        for (uint64_t id : line->GetRoads())
            if (Entity* road = World::GetEntityById(id))
                if (Physics* body = road->GetComponent<Physics>(); body && body->GetDistanceStreaming())
                    race.pinned.push_back(id);
        line->KeepCollisionLoaded();

        race.live_traffic = line->HasTraffic();
        race.closure_radius = max(0.f, settings.closure_radius);
        race.closure_seconds = settings.closure_seconds;
        const float r = race.closure_radius;
        for (size_t i = 0; r > 0 && i < line->GetCount(); i += 4)
        {
            const auto& p = line->GetPoint(i);
            if (race.live_traffic && p.distance >= settings.closure_length)
                break;
            // A cell spans one diameter, so at most four cells touch a sample.
            const Vector3& c = p.center;
            const int split_x = cell(c.x - r, c.z) != cell(c.x + r, c.z);
            const int split_z = cell(c.x, c.z - r) != cell(c.x, c.z + r);
            for (int x = 0; x <= split_x; ++x)
                for (int z = 0; z <= split_z; ++z)
                    race.closure[cell(c.x + (x ? r : -r), c.z + (z ? r : -r))].push_back(c);
        }

        for (size_t i = 0; i < settings.grid.size(); ++i)
        {
            const GridEntry& entry = settings.grid[i];
            const size_t idx = index_at(race.start - entry.setback);
            const auto& p = line->GetPoint(idx);
            const float offset = p.half_width < settings.min_grid_half_width ? 0.f : entry.lateral;
            const Vector3 grid = p.center + p.right * offset;
            const Quaternion rot = Quaternion::FromLookRotation(line->DirectionAt(idx));
            if (i == 0)
            {
                car->SetExternallyControlled(true);
                car->SetThrottle(0);
                car->SetSteering(0);
                car->SetBrake(0);
                car->SetHandbrake(1);
                car->PlaceAt(grid, rot);
                continue;
            }
            Car::Config config;
            config.car_file = files[i];
            config.position = grid + Vector3::Up;
            config.paint_color = Color(entry.paint.x, entry.paint.y, entry.paint.z);
            config.drivable = true;
            Car* rival = Car::Create(config);
            if (!rival || !rival->GetRootEntity() || !rival->GetRootEntity()->GetComponent<Physics>())
            {
                if (rival) rival->Destroy();
                restore(true);
                return false;
            }
            rival->GetRootEntity()->SetTransient(true);
            rival->GetRootEntity()->SetObjectName("race_rival_" + to_string(i));
            rival->PlaceAt(grid, rot);
            CarPhysics::Get(*rival->GetRootEntity()->GetComponent<Physics>()).PrewarmTireGeometry();
            rival->SetAiDriver(make_unique<AiDriver>(line, entry.driver));
            rival->GetAiDriver()->SetGridWaiting(true);
            race.field.push_back({rival});
        }
        if (settings.rain >= 0)
        {
            race.previous_rain = Environment::GetRain();
            race.previous_wetness = Weather::GetWetness();
            race.previous_puddles = Weather::GetRainPuddliness();
            Environment::SetRain(max(race.previous_rain, settings.rain));
            Weather::SetWetness(settings.wetness, max(race.previous_puddles, settings.puddles));
        }
        build_gates(settings.gate_spacing);
        pending_result.reset();
        SP_LOG_INFO("Road race grid: %s, %.0f m, %zu gates, %zu drivers, %s", race.name.c_str(), race.finish - race.start,
            race.gates.size(), race.field.size(), AiDifficultyDisplayName(race.player_driver.difficulty));
        return true;
    }

    Entity* CreateMarker()
    {
        Entity* marker = World::CreateEntity();
        marker->SetTransient(true);
        auto& owner = race.phase == Phase::Idle ? beacons : race.props;
        owner.push_back(marker->GetObjectId());
        return marker;
    }

    tuple<Vector3, Vector3, float> GetGate(int gate)
    {
        if (!race.line || gate < 0 || gate > static_cast<int>(race.gates.size()))
            return {};
        const size_t index = gate ? race.gates[gate - 1] : index_at(race.start);
        const auto& p = race.line->GetPoint(index);
        // Live routes follow one lane. Span all lanes so passing cars clear the uprights.
        const Vector3 center = p.center + p.right * (0.5f * (p.room_right - p.room_left));
        return {center, race.line->DirectionAt(index), 0.5f * (p.room_left + p.room_right)};
    }

    tuple<Vector3, Vector3, Vector3, float, float> Sample(float distance)
    {
        if (!race.line)
            return {};
        const size_t index = index_at(distance);
        const auto& p = race.line->GetPoint(index);
        return {p.center, race.line->DirectionAt(index), p.right, p.room_left, p.room_right};
    }

    bool GetStatus(Status& out)
    {
        if (race.field.empty() || !alive(race.field.front().car))
            return false;
        const auto& me = race.field.front();
        out.phase = race.phase == Phase::Grid ? "grid" : HasFinished() ? "results" : "running";
        out.name = race.name;
        out.detail = race.result_info;
        out.clock = race.clock;
        out.time = me.time;
        out.start = race.start;
        out.finish = race.finish;
        out.place = race.place;
        out.drivers = static_cast<int>(race.field.size());
        out.lap = min(race.laps, static_cast<int>(me.next / race.gates.size()) + 1);
        out.laps = race.laps;
        out.gate = static_cast<int>(me.next % race.gates.size()) + 1;
        out.gates = static_cast<int>(race.gates.size());
        if (race.phase != Phase::Running)
            return true;

        const auto& target = race.line->GetPoint(race.gates[out.gate - 1]);
        Entity* root = me.car->GetRootEntity();
        const Vector3 ahead = target.center - root->GetPosition();
        // A straight bearing to a gate can point across the infield.
        // Follow the road on approach, then aim directly through the gate.
        Vector3 bearing = ahead;
        if (ahead.LengthSquared() > 65.f * 65.f)
        {
            const auto sample = race.line->Project(root->GetPosition(), 0, true);
            const Vector3 center = race.line->GetPoint(sample.index).center;
            float remaining = target.distance - sample.distance;
            if (race.line->IsClosed() && remaining < 0)
                remaining += race.line->GetLength();
            if (remaining > 65 && remaining < 300 && Vector3::DistanceSquared(center, root->GetPosition()) < 400)
                bearing = race.line->GetPoint(index_at(sample.distance + 65)).center - root->GetPosition();
        }
        out.bearing = atan2f(bearing.Dot(root->GetRight()), bearing.Dot(root->GetForward())) * rad_to_deg;
        out.distance = ahead.Length();
        return true;
    }

    void Leave(bool go_home)
    {
        if (race.phase != Phase::Idle)
        {
            HoldInput();
            restore(go_home);
        }
    }

    bool Recover()
    {
        return race.phase == Phase::Running && alive(race.field.front().car) && recover(race.field.front());
    }

    void Tick(float dt)
    {
        if (!Engine::IsPlayingUnpaused() || World::IsLoadingFromFile())
            return;
        consumed = held || race.phase != Phase::Idle;
        held = false;
        if (race.phase == Phase::Idle)
            return;
        Car* car = Car::GetPlayerCar();
        if (!car || car != race.field.front().car || !car->IsOccupied())
            restore(false);
        else if (!HasFinished())
            run(car, dt);
    }

    vector<Car*> GetField()
    {
        vector<Car*> field;
        if (race.field.empty())
            return field;
        const auto cars = Car::GetAll();
        for (const auto& entrant : race.field)
        {
            if (find(cars.begin(), cars.end(), entrant.car) == cars.end() || !entrant.car->GetRootEntity())
                return {};
            field.push_back(entrant.car);
        }
        return field;
    }

    bool HasFinished() { return race.phase == Phase::Results; }

    bool ConsumeResult(Result& out)
    {
        if (!pending_result)
            return false;
        out = *pending_result;
        pending_result.reset();
        return true;
    }

    void SetEventInfo(const string& id, const string& detail)
    {
        if (detail.empty())
            event_info.erase(id);
        else
            event_info[id] = detail;
    }

    string GetEventInfo(const string& id)
    {
        const auto info = event_info.find(id);
        return info == event_info.end() ? string{} : info->second;
    }

    void SetResultInfo(const string& detail)
    {
        if (HasFinished())
            race.result_info = detail;
    }

    bool SetPlayerAutopilot(bool enabled)
    {
        if (race.field.empty() || (enabled && race.phase == Phase::Results))
            return false;
        Car* player = race.field.front().car;
        if (!alive(player) || !player->IsOccupied())
            return false;
        if (enabled && player->GetAiDriver())
            return race.autopilot;
        if (!enabled && race.autopilot && player->GetAiDriver() && player->GetAiDriver()->GetLine() == race.line)
            player->SetAiDriver(nullptr);
        race.autopilot = enabled;
        if (enabled && race.phase == Phase::Running)
        {
            player->SetAiDriver(make_unique<AiDriver>(race.line, race.player_driver));
        }
        return true;
    }

    shared_ptr<RacingLine> ActiveLine()
    {
        return race.phase == Phase::Running ? race.line : nullptr;
    }

    bool ConsumesCarInput() { return consumed || held || race.phase != Phase::Idle; }

    bool Reserves(const Vector3& position)
    {
        if (race.closure.empty() || (race.live_traffic && race.clock > race.closure_seconds))
            return false;
        const auto it = race.closure.find(cell(position.x, position.z));
        if (it == race.closure.end())
            return false;
        for (const auto& point : it->second)
            if (Vector3::DistanceSquared(position, point) < race.closure_radius * race.closure_radius && fabsf(position.y - point.y) < 6.f)
                return true;
        return false;
    }

    void Clear()
    {
        restore(false);
        pending_result.reset();
        event_info.clear();
        remove(beacons);
        consumed = held = false;
        network.reset();
        preview.reset();
        preview_flags = -1;
    }

    float GetCourse(Entity* course, size_t count, vector<Vector3>& points, bool& closed)
    {
        points.clear();
        const auto line = course && count > 1 && !World::IsLoadingFromFile() ? compile(course, anchors(course)) : nullptr;
        if (!line || line->GetCount() == 0)
            return 0;
        const size_t last = line->GetCount() - 1;
        const size_t kept = min(count, line->GetCount());
        for (size_t i = 0; i < kept; ++i)
            points.push_back(line->GetPoint(kept > 1 ? i * last / (kept - 1) : 0).center);
        closed = line->IsClosed();
        return line->GetLength() - (closed ? 0.f : start_offset + sprint_runoff);
    }

    float Preview(Entity* course)
    {
        if (Engine::IsFlagSet(EngineMode::Playing) || Spline::HasPendingRoadWork())
            return 0;
        const auto points = anchors(course);
        const int flags = course->HasTag("race_circuit") + 2 * course->HasTag("race_live");
        if (points != preview_markers || preview_revision != Spline::GetRoadNetworkRevision() || flags != preview_flags)
        {
            preview = compile(course, points);
            preview_markers = points;
            preview_revision = Spline::GetRoadNetworkRevision();
            preview_flags = flags;
        }
        const Color color(.65f, 1, .03f);
        const auto lift = Vector3::Up * .6f;
        for (size_t i = 0; i < points.size(); ++i)
        {
            const Color tint = i == 0 ? Color(1, .55f, .08f) : color;
            Renderer::DrawCircle(points[i] + lift, Vector3::Up, 3, 20, tint);
            Renderer::DrawLine(points[i], points[i] + Vector3::Up * 5, tint, tint);
        }
        if (!preview)
            return 0;
        for (size_t i = 1; i < preview->GetCount(); ++i)
            Renderer::DrawLine(preview->GetPoint(i-1).center + lift, preview->GetPoint(i).center + lift, color, color);
        if (preview->IsClosed())
            Renderer::DrawLine(preview->GetPoint(preview->GetCount()-1).center + lift, preview->GetPoint(0).center + lift, color, color);
        return preview->GetLength() - (preview->IsClosed() ? 0.f : start_offset + sprint_runoff);
    }
}
