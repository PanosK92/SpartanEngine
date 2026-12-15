/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "RoadRace.h"
#include <optional>
#include <unordered_map>
#include "World.h"
#include "Entity.h"
#include "RoadTrafficWorld.h"
#include "Environment.h"
#include "Weather.h"
#include "components/Camera.h"
#include "components/Physics.h"
#include "components/Render.h"
#include "../car/Car.h"
#include "../car/CarPhysics.h"
#include "../car/CarPresets.h"
#include "../car/AiDriver.h"
#include "../car/RacingLine.h"
#include "../core/Engine.h"
#include "../input/Input.h"
#include "../ui/Hud.h"
#include "../geometry/Mesh.h"
#include "../rendering/Material.h"
#include "../rendering/Renderer.h"

namespace spartan::road_race
{
    using namespace std;
    using namespace math;

    namespace
    {
        constexpr float start = 40.0f;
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
            bool senna = false;
        };
        Session race;
        // The script ticks before the race. Keep a finish available across restore().
        optional<Result> pending_result;
        unordered_map<string, string> event_info;
        vector<uint64_t> meets;
        vector<uint64_t> beacons;
        bool found_meets = false;
        // Keep control ownership through the frame that dismisses results.
        bool consumed = false;
        bool offered = false;
        size_t choice = 0;
        float error_time = 0;
        shared_ptr<road_traffic::Network> network;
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
                network = make_shared<road_traffic::Network>(road_traffic::BuildWorldNetwork());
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

        // Keep the decoration visual only. Cars can recover through a missed gate.
        void panel(vector<uint64_t>& ids, const Vector3& pos, const Vector3& size, const Quaternion& rotation, bool bright)
        {
            static shared_ptr<Material> colors[2];
            auto& material = colors[bright ? 1 : 0];
            if (!material)
            {
                material = make_shared<Material>();
                material->SetObjectName(bright ? "race_gate_lime" : "race_gate_ink");
                material->SetColor(bright ? Color(.68f, 1.0f, .035f) : Color(.012f, .022f, .032f));
                if (bright)
                    // A backlit sign (~120 nits), so its reflection stays lime on wet roads.
                    material->SetPropertyRuntime(MaterialProperty::EmissiveFromAlbedo, .0012f);
            }
            Entity* e = World::CreateEntity();
            e->SetObjectName("race_marker");
            e->SetTransient(true);
            e->SetPositionAndRotation(pos, rotation);
            e->SetScale(size);
            Render* render = e->AddComponent<Render>();
            render->SetMesh(MeshType::Cube);
            render->SetMaterial(material);
            ids.push_back(e->GetObjectId());
        }

        void arch(vector<uint64_t>& ids, const Vector3& pos, Vector3 dir, float width, bool gantry)
        {
            dir.y = 0;
            dir.Normalize();
            const Vector3 right = Vector3::Up.Cross(dir);
            const Quaternion q = Quaternion::FromLookRotation(dir, Vector3::Up);
            for (float s : {-1.f, 1.f})
            {
                const Vector3 base = pos + right * (s * width);
                panel(ids, base + Vector3::Up * 2.7f, {.32f, 6.1f, .32f}, q, false);
                panel(ids, base + right * (s * .53f) + Vector3::Up * 3.85f, {.87f, 3.65f, .12f}, q, true);
                panel(ids, base + Vector3::Up * .85f, {.48f, .65f, .48f}, q, true);
            }
            if (gantry)
            {
                panel(ids, pos + Vector3::Up * 5.75f, {width * 2 + .8f, 1.2f, .42f}, q, false);
                for (int i = -5; i <= 5; ++i)
                    panel(ids, pos + right * (.5f * i) + Vector3::Up * (5.75f + (i % 2 ? .25f : -.25f)), {.5f,.5f,.46f}, q, true);
            }
        }

        size_t index_at(float distance)
        {
            float fraction;
            return race.line->IndexAt(distance, fraction);
        }

        void dress()
        {
            auto& line = *race.line;
            const bool circuit = line.IsClosed();
            const size_t first = index_at(start);
            // Live routes are measured from the home lane. A clean pass in
            // another lane must still cross the gate and clear its uprights.
            auto add_gate = [&](size_t index, bool finish)
            {
                const auto& p = line.GetPoint(index);
                const Vector3 center = p.center + p.right * (0.5f * (p.room_right - p.room_left));
                arch(race.props, center, line.DirectionAt(index), 0.5f * (p.room_left + p.room_right), finish);
            };
            add_gate(first, true);
            const int count = max(2, static_cast<int>(ceilf((race.finish - start) / 225.f)));
            for (int i = 1; i <= count; ++i)
            {
                const size_t idx = circuit && i == count ? first : index_at(start + (race.finish - start) * i / count);
                race.gates.push_back(idx);
                if (idx != first)
                    add_gate(idx, i == count);
            }
            // Catch the outside of each bend with a striped barrier and three arrows.
            for (float d = start + 45; d < race.finish - 30; d += 8)
            {
                const Vector3 in = line.DirectionAt(index_at(d - 20));
                const Vector3 out = line.DirectionAt(index_at(d + 20));
                if (in.Dot(out) > .945f)
                    continue;
                const float side = Vector3::Up.Cross(in).Dot(out) > 0 ? 1.f : -1.f;
                const auto& p = line.GetPoint(index_at(d));
                const float outside = side > 0 ? p.room_left : p.room_right;
                const Vector3 base = p.center - p.right * (side * (outside + .55f));
                const Quaternion q = Quaternion::FromLookRotation(in);
                const Vector3 across = Vector3::Up.Cross(in);
                panel(race.props, base + Vector3::Up * 1.4f, {5.6f, 2.6f, .22f}, q, false);
                for (int k = -1; k <= 1; ++k)
                    for (float s : {-1.f, 1.f})
                    {
                        Vector3 center = base + across * (k * 1.56f) + Vector3::Up * (1.4f + s * .51f);
                        panel(race.props, center, {1.25f, .31f, .29f}, q * Quaternion::FromEulerAngles(0, 0, -side * s * 53.f), true);
                    }
                d += 70;
            }
        }

        uint64_t cell(float x, float z)
        {
            return (uint64_t(uint32_t(int32_t(floorf(x / 48.f)))) << 32) | uint32_t(int32_t(floorf(z / 48.f)));
        }

        AiDriverSettings grid_settings(int index)
        {
            AiDriverSettings settings;
            settings.learning = false;
            settings.launch_delay = .15f * index;
            if (race.senna)
            {
                settings.difficulty = AiDifficulty::Senna;
                settings.skill = AiDifficultyDefaultSkill(settings.difficulty);
                settings.aggression = AiDifficultyDefaultAggression(settings.difficulty);
            }
            else
            {
                settings.difficulty = AiDifficulty::Club;
                settings.skill = index == 0 ? .82f : .62f + .05f * index;
                settings.max_speed = index == 0 ? 60.f : 52.f + index * 2;
            }
            return settings;
        }

        bool begin(Entity* course, Car* car)
        {
            auto line = compile(course, anchors(course));
            if (!line || line->GetLength() < 250 || !car->GetDefinition())
                return false;

            // Optional race_rival children select catalogue cars in grid order.
            // An unassigned slot uses the player's car as in single-make races.
            vector<string> rivals;
            for (Entity* child : course->GetChildren())
            {
                if (!child->HasTag("race_rival") || !child->GetActive()) continue;
                const auto& registry = ::car::preset_registry;
                const auto entry = find_if(registry.begin(), registry.end(), [child](const auto& preset)
                {
                    return preset.definition && preset.definition->name == child->GetObjectName();
                });
                if (entry == registry.end())
                {
                    SP_LOG_WARNING("Unknown race rival '%s'", child->GetObjectName().c_str());
                    return false;
                }
                rivals.push_back(entry->definition->file_path);
            }
            race.senna = course->HasTag("race_senna");
            race.line = line;
            race.id = to_string(course->GetObjectId());
            race.name = course->GetObjectName();
            race.home = car->GetRootEntity()->GetPosition();
            race.orientation = car->GetRootEntity()->GetRotation();
            race.laps = line->IsClosed() && course->HasTag("race_two_laps") ? 2 : 1;
            // Leave braking distance beyond the timing line of a sprint.
            race.finish = line->GetLength() + (line->IsClosed() ? start : -105.f);
            race.telemetry = car->GetShowTelemetry();
            car->SetShowTelemetry(false);
            auto& controls = CarPhysics::Get(*car->GetRootEntity()->GetComponent<Physics>());
            race.brake_reverse = controls.GetVehicleBrakeReverseEnabled();
            controls.SetVehicleBrakeReverseEnabled(false);
            race.field.push_back({car});
            race.phase = Phase::Grid;
            race.clock = -3.5f;
            for (uint64_t id : line->GetRoads())
                if (Entity* road = World::GetEntityById(id))
                    if (Physics* body = road->GetComponent<Physics>(); body && body->GetDistanceStreaming())
                        race.pinned.push_back(id);
            line->KeepCollisionLoaded();
            const bool traffic = course->HasTag("race_live");
            race.live_traffic = traffic;
            for (size_t i = 0; i < line->GetCount(); i += 4)
            {
                const auto& p = line->GetPoint(i);
                if (traffic && p.distance >= 100)
                    break;
                // Register in all cells touched by the exclusion radius so
                // civilian updates need just one lookup, even on long circuits.
                const Vector3& c = p.center;
                const int split_x = cell(c.x - 18, c.z) != cell(c.x + 18, c.z);
                const int split_z = cell(c.x, c.z - 18) != cell(c.x, c.z + 18);
                for (int x = 0; x <= split_x; ++x)
                    for (int z = 0; z <= split_z; ++z)
                        race.closure[cell(c.x + (x ? 18 : -18), c.z + (z ? 18 : -18))].push_back(c);
            }

            const Color paints[] = { Color(.02f,.18f,.62f), Color(.91f,.52f,.035f), Color(.74f,.78f,.79f) };
            for (int i = 0; i <= 3; ++i)
            {
                const int slot = i == 0 ? 3 : i - 1;
                const size_t idx = index_at(start - 6 - slot * 8);
                const auto& p = line->GetPoint(idx);
                const float offset = traffic || p.half_width < 4 ? 0 : (slot % 2 ? -2.1f : 2.1f);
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
                config.car_file = i <= static_cast<int>(rivals.size()) ? rivals[i-1] : car->GetDefinition()->file_path;
                config.position = grid + Vector3::Up;
                config.paint_color = paints[i-1];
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
                rival->SetAiDriver(make_unique<AiDriver>(line, grid_settings(i)));
                rival->GetAiDriver()->SetGridWaiting(true);
                race.field.push_back({rival});
            }
            if (course->HasTag("race_rain"))
            {
                // Start on an already wet grid. Otherwise puddles take most of a sprint to form.
                race.previous_rain = Environment::GetRain();
                race.previous_wetness = Weather::GetWetness();
                race.previous_puddles = Weather::GetRainPuddliness();
                Environment::SetRain(max(race.previous_rain, 0.45f));
                Weather::SetWetness(1.0f, max(race.previous_puddles, 0.22f));
            }
            dress();
            pending_result.reset();
            SP_LOG_INFO("Road race grid: %s, %.0f m, %zu gates, %zu drivers, %s", race.name.c_str(), race.finish - start, race.gates.size(), race.field.size(), AiDifficultyDisplayName(grid_settings(0).difficulty));
            return true;
        }

        const Vector4 ink(.035f,.056f,.077f,.94f), lime(.80f,1.f,.27f,1.f), white(1,1,1,1);

        void card(const string& heading, const string& primary, const string& hint, bool lower = false, const string& detail = {})
        {
            const Vector2 screen = hud::get_size();
            const float s = clamp(screen.x / 1600.f, .65f, 1.5f);
            const float x = screen.x * .5f;
            const size_t split = detail.find('\n');
            const float extra = detail.empty() ? 0 : (split == string::npos ? 28.f : 50.f) * s;
            const float y = lower ? screen.y * .73f - extra : screen.y * .065f;
            hud::rect(x-240*s,y,480*s,109*s+extra,ink,7*s);
            hud::rect(x-240*s,y,4*s,109*s+extra,lime,2*s);
            hud::text(heading,x,y+11*s,14*s,lime,"bold",.5f,1.2f*s);
            hud::text(primary,x,y+33*s,29*s,white,"bold",.5f,0);
            if (!detail.empty())
            {
                auto row = [&](const string& text, float top, float size, const Vector4& color, const string& font)
                {
                    const float width = hud::text_width(text, size*s, font, 0);
                    if (width > 440*s)
                        size *= 440*s / width;
                    hud::text(text, x, y+top*s, size*s, color, font, .5f, 0);
                };
                row(detail.substr(0, split), 71, 18, lime, "bold");
                if (split != string::npos)
                    row(detail.substr(split + 1), 94, 15, white, "regular");
                hud::line(x-216*s,y+67*s+extra,x+216*s,y+67*s+extra,{1,1,1,.16f},s);
            }
            hud::text(hint,x,y+78*s+extra,15*s,white,"regular",.5f,.25f*s);
        }

        bool pressed(KeyCode key, KeyCode pad)
        {
            return Input::GetKeyDown(key) || Input::GetKeyDown(pad);
        }

        void offer(Car* car, float dt)
        {
            if (!found_meets)
            {
                found_meets = true;
                for (Entity* e : World::GetEntities())
                    if (e->HasTag("race_meet") && e->GetActive())
                        meets.push_back(e->GetObjectId());
                for (uint64_t id : meets)
                    if (Entity* e = World::GetEntityById(id))
                        arch(beacons, e->GetPosition(), e->GetForward(), 6, true);
            }
            if (!car || !car->IsOccupied() || car->IsExternallyControlled() || World::GetActiveCameraOverride())
                return;
            Entity* root = car->GetRootEntity();
            for (uint64_t id : meets)
            {
                Entity* meet = World::GetEntityById(id);
                if (!meet || !meet->GetActive())
                    continue;
                const float distance = Vector3::Distance(meet->GetPosition(), root->GetPosition());
                if (distance > 48)
                    continue;
                vector<Entity*> courses;
                for (Entity* course : meet->GetChildren())
                    if (course->GetActive() && (course->HasTag("race_sprint") || course->HasTag("race_circuit")))
                        courses.push_back(course);
                if (courses.empty())
                    continue;
                if (pressed(KeyCode::Arrow_Right, KeyCode::DPad_Right))
                    ++choice;
                if (pressed(KeyCode::Arrow_Left, KeyCode::DPad_Left))
                    choice += courses.size()-1;
                choice %= courses.size();
                Entity* course = courses[choice];
                Physics* body = root->GetComponent<Physics>();
                offered = distance < 19 && body && body->GetLinearVelocity().Length() < 6;
                const string type = course->HasTag("race_sprint") ? "SPRINT" :
                    (course->HasTag("race_two_laps") ? "CIRCUIT  /  2 LAPS" : "CIRCUIT  /  1 LAP");
                error_time -= dt;
                const auto info = event_info.find(to_string(course->GetObjectId()));
                card(type + (course->HasTag("race_live") ? "   /   LIVE TRAFFIC" : "   /   CLOSED ROADS"),
                     course->GetObjectName(), error_time > 0 ? "Course unavailable. Check the route markers." :
                     !offered ? "Slow down and approach the starting arch" :
                     courses.size() > 1 ? "LEFT / RIGHT    Choose event        X    Race" : "X    Race", true,
                     info == event_info.end() ? "" : info->second);
                if (offered && pressed(KeyCode::X, KeyCode::Button_West) && !begin(course, car))
                    error_time = 4;
                return;
            }
        }

        string clock_text(float time)
        {
            char result[32];
            snprintf(result, sizeof(result), "%02d:%05.2f", int(time / 60), fmodf(time, 60));
            return result;
        }

        bool recover(Entrant& entry)
        {
            const size_t gate = entry.next % race.gates.size();
            const size_t index = gate ? race.gates[gate-1] : index_at(start);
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
                {
                    card(race.name, race.clock < -3 ? "GET READY" : to_string(int(ceilf(-race.clock))), "Hold throttle to launch");
                    return;
                }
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
            if (race.phase == Phase::Results)
            {
                card("FINISH    /    " + race.name, to_string(race.place) + " / 4      " + clock_text(me.time),
                     "X    Return to meet        ENTER / A    Continue", false, race.result_info);
                if (pressed(KeyCode::Enter, KeyCode::Button_South))
                    restore(false);
                else if (pressed(KeyCode::X, KeyCode::Button_West))
                    restore(true);
                return;
            }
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
                return;
            }

            const size_t gate = me.next % race.gates.size();
            const auto& target = race.line->GetPoint(race.gates[gate]);
            Entity* root = player->GetRootEntity();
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
            const float angle = atan2f(bearing.Dot(root->GetRight()), bearing.Dot(root->GetForward())) * 57.29578f;
            const string direction = fabsf(angle) > 110 ? "TURN BACK" : angle > 17 ? "RIGHT" : angle < -17 ? "LEFT" : "AHEAD";
            string lap = race.laps > 1 ? "LAP " + to_string(me.next / race.gates.size()+1) + " / 2      " : "";
            const string info = lap + "GATE " + to_string(gate+1) + " / " + to_string(race.gates.size()) + "      " + clock_text(race.clock);
            const string guidance = race.clock < 1 ? "GO" : direction + "   " + to_string(int(ahead.Length())) + " m";
            card(info, to_string(race.place) + " / 4      " + guidance, "R    Repair here     X    Checkpoint     BACKSPACE / D-PAD RIGHT    Abandon");
            if (pressed(KeyCode::X, KeyCode::Button_West))
                recover(me);
        }
    }

    void Tick(float dt)
    {
        if (!Engine::IsPlayingUnpaused() || World::IsLoadingFromFile())
            return;
        consumed = race.phase != Phase::Idle;
        offered = false;
        if (found_meets && meets.empty() && !consumed)
            return;
        Car* car = Car::GetPlayerCar();
        if (race.phase == Phase::Idle)
            offer(car, dt);
        else if (!car || car != race.field.front().car || !car->IsOccupied())
            restore(false);
        else if (pressed(KeyCode::Backspace, KeyCode::DPad_Right))
            restore(true);
        else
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
            player->SetAiDriver(make_unique<AiDriver>(race.line, grid_settings(0)));
        }
        return true;
    }

    shared_ptr<RacingLine> ActiveLine()
    {
        return race.phase == Phase::Running ? race.line : nullptr;
    }

    bool ConsumesCarInput() { return consumed || offered || race.phase != Phase::Idle; }

    bool Reserves(const Vector3& position)
    {
        if (race.closure.empty() || (race.live_traffic && race.clock > 5))
            return false;
        const auto it = race.closure.find(cell(position.x, position.z));
        if (it == race.closure.end())
            return false;
        for (const auto& point : it->second)
            if (Vector3::DistanceSquared(position, point) < 18.f * 18.f && fabsf(position.y - point.y) < 6.f)
                return true;
        return false;
    }

    void Clear()
    {
        restore(false);
        pending_result.reset();
        event_info.clear();
        remove(beacons);
        meets.clear();
        found_meets = consumed = offered = false;
        choice = 0;
        error_time = 0;
        network.reset();
        preview.reset();
        preview_flags = -1;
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
        return preview->GetLength() - (preview->IsClosed() ? 0.f : start + 105.f);
    }
}
