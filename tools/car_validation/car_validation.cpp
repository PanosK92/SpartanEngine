// Standalone fixture for the production vehicle_validate command.
#include "pch.h"
#include "car/car_simulation.h"
#include "car/car_thermal.h"
#include "car/car_inertia.h"
#include "car/car_chassis_collision.h"
#include <charconv>
#include <chrono>
#include "file_system/file_system.h"
#include <physx/PxPhysicsAPI.h>
#include "physics/physics_scene_config.h"
#include "physics/physics_scene_origin.h"
#include "physics/physics_step.h"
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;
using namespace physx;

#ifdef SPARTAN_VALIDATION_CONSTANT_ROLLING
constexpr int constant_rolling = 1;
#else
constexpr int constant_rolling = 0;
#endif

// Directory adapter for the shared XML catalogue, without editor/SDL dependencies.
namespace spartan
{
    bool FileSystem::Exists(const std::string& p) { return fs::exists(p); }
    bool FileSystem::IsDirectory(const std::string& p) { return fs::is_directory(p); }
    std::string FileSystem::GetFileNameFromFilePath(const std::string& p) { return fs::path(p).filename().generic_string(); }
    std::string FileSystem::GetExtensionFromFilePath(const std::string& p) { return fs::path(p).extension().generic_string(); }
    std::string FileSystem::GetParentDirectory(const std::string& p) { return fs::path(p).parent_path().generic_string(); }

    static std::vector<std::string> entries(const std::string& path, bool folders)
    {
        std::vector<std::string> result;
        for (const auto& entry : fs::directory_iterator(path))
            if (folders ? entry.is_directory() : entry.is_regular_file()) result.push_back(entry.path().generic_string());
        std::sort(result.begin(), result.end());
        return result;
    }

    std::vector<std::string> FileSystem::GetDirectoriesInDirectory(const std::string& path) { return entries(path, true); }
    std::vector<std::string> FileSystem::GetFilesInDirectory(const std::string& path) { return entries(path, false); }
}

// Reuse the same compound and aero vertices on every fresh assembly.
// The owner lives until the last trial, before the PhysX instance is released.
struct validation_chassis
{
    std::vector<car::chassis_collision::mesh_ptr> meshes;
    std::vector<PxConvexMesh*> shapes;
    std::vector<PxVec3> vertices;

    void load(const fs::path& path, const std::string& car_id, PxPhysics& physics)
    {
        using namespace car::chassis_collision;
        std::ifstream file(path);
        std::string line;
        if (!std::getline(file, line) || line != "hull,x,y,z,vertices,car")
            throw std::runtime_error("Expected a tagged vehicle_export_hull CSV. Export again from the current engine.");
        size_t total = 0;
        std::vector<std::vector<PxVec3>> groups;
        while (std::getline(file, line))
        {
            const char* cursor = line.data();
            const char* end = cursor + line.size();
            auto read = [&](auto& value)
            {
                const auto [next, error] = std::from_chars(cursor, end, value);
                if (error != std::errc{} || next == end || *next != ',')
                    throw std::runtime_error("Invalid hull CSV row");
                cursor = next + 1;
            };
            size_t index;
            PxVec3 point;
            size_t declared;
            read(index); read(point.x); read(point.y); read(point.z); read(declared);
            if (car_id != cursor) throw std::runtime_error("Chassis export belongs to a different car");
            if (groups.empty()) total = declared;
            if (declared != total) throw std::runtime_error("Inconsistent hull vertex count");
            if (!point.isFinite() || index >= max_hulls || (index != groups.size() && index + 1 != groups.size()))
                throw std::runtime_error("Expected finite points in consecutive hulls starting at zero");
            if (index == groups.size()) groups.emplace_back();
            if (groups.back().size() >= max_vertices) throw std::runtime_error("Too many hull vertices");
            groups.back().push_back(point);
        }
        if (!file.eof() || groups.empty()) throw std::runtime_error("Empty or incomplete chassis export");
        const PxCookingParams cooking(physics.getTolerancesScale());
        for (const auto& group : groups)
        {
            auto mesh = cook(group, cooking, physics.getPhysicsInsertionCallback());
            if (!mesh || mesh->getNbVertices() != group.size())
                throw std::runtime_error("Failed to reproduce exported convex hull");
            vertices.insert(vertices.end(), mesh->getVertices(), mesh->getVertices() + mesh->getNbVertices());
            shapes.push_back(mesh.get());
            meshes.push_back(std::move(mesh));
        }
        if (vertices.size() != total) throw std::runtime_error("Incomplete chassis export");
    }
};

struct fixture
{
    car::setup_params params;
    float dt, temperature;
    fs::path traces;
    const validation_chassis* chassis = nullptr;
    float air = 20, road = 20, pressure = 101325;
    PxVec3 wind = PxVec3(0);
    mutable spartan::PhysicsSceneOrigin origin;
    bool dirt_straight = false;
    bool engage_front = false;

    void record(car::Simulation& vehicle, const char* name) const
    {
        if (traces.empty()) return;
        vehicle.set_log_skeleton(false);
        vehicle.set_telemetry_path((traces / name).string());
        vehicle.set_log_to_file(true);
    }

    void initialize(car::Simulation& vehicle, const car::car_preset& preset, bool settle = true) const
    {
        // Each new vehicle starts at the same world origin on the infinite plane.
        if (!origin.offset.isZero())
        {
            params.scene->shiftOrigin(-origin.offset);
            origin.offset = PxVec3(0);
        }
        if (dirt_straight) vehicle.surface_resolver = [](const PxRigidActor*) { return car::surface_dirt; };
        vehicle.get_spec() = preset;
        vehicle.environment_enabled = true;
        vehicle.ambient_temperature = air;
        vehicle.road_temperature = road;
        vehicle.ambient_pressure = pressure;
        vehicle.air_density = pressure / (287.05f * (air + 273.15f));
        vehicle.wind_velocity = wind;
        if (!vehicle.setup(params) || !vehicle.has_multibody()) throw std::runtime_error("Vehicle assembly failed");
        if (chassis && (!vehicle.set_chassis(chassis->shapes, chassis->vertices, params.physics) ||
            vehicle.get_body()->getNbShapes() != chassis->shapes.size()))
            throw std::runtime_error("Incomplete validation chassis assembly");
        if (engage_front && !vehicle.set_four_wheel_drive(true))
            throw std::runtime_error("Could not engage front axle");
        vehicle.set_parked(false);
        vehicle.set_handbrake(0);
        for (int i = 0; i < 4; ++i)
        {
            auto& tire = vehicle.get_wheel_state(i).thermal;
            tire.reset_temperature(temperature);
        }
        if (settle) for (int i = 0; i < int(1.0f / dt + 0.5f); ++i) step(vehicle);
    }

    float step(car::Simulation& vehicle) const
    {
        // Match the game's floating origin, using the chassis as the camera focus.
        // Kilometre-scale coordinates lose the small TGS increments near a stop.
        const PxVec3 focus = vehicle.get_body()->getGlobalPose().p + origin.offset;
        const PxVec3 shift = origin.Update(*params.scene, focus);
        if (!shift.isZero()) vehicle.shift_origin(shift);
        const float previous_boost = vehicle.get_boost_pressure();
        vehicle.tick(dt);
        const auto& engine = vehicle.get_spec();
        if (engine.turbo_enabled && engine.forced_induction == 0 && vehicle.get_exhaust_load() == 0 && previous_boost > 0)
        {
            // With no exhaust input the stored pressure must decay, even
            // when the pedal stays down during a clutch-open shift.
            const float expected = previous_boost * expf(-2 * engine.boost_spool_rate * dt);
            if (!(fabsf(vehicle.get_boost_pressure() - expected) <= 1e-5f * PxMax(1.0f, previous_boost)))
                throw std::runtime_error("Unpowered turbo pressure decay");
        }
        const auto& aero = vehicle.get_aero_debug();
        if (aero.valid)
        {
            const auto lift = aero.front_downforce + aero.rear_downforce;
            const float scale = lift.magnitude() * aero.velocity.magnitude();
            if (!(fabsf(lift.dot(aero.velocity)) <= 1e-5f * scale + 0.01f))
                throw std::runtime_error("Aerodynamic lift has a component along the relative wind");
        }
        params.scene->simulate(dt);
        params.scene->fetchResults(true);
        const auto& v = vehicle.get_body()->getLinearVelocity();
        if (!v.isFinite()) throw std::runtime_error("Non-finite vehicle velocity");
        return sqrtf(v.x*v.x + v.z*v.z);
    }

    // Replay the command and environment channels of an engine recording.
    // Keep the simulated pose, tire forces and assist outputs independent.
    void replay(const car::car_preset& preset, const fs::path& source) const
    {
        std::ifstream file(source);
        std::string line;
        if (!std::getline(file, line)) throw std::runtime_error("Missing replay header");
        const auto destination = traces / "replay.csv";
        if (fs::exists(destination)) throw std::runtime_error("Use a fresh replay directory");

        // The vehicle CSV has quoted names and a potentially very large
        // trailing skeleton. Stop splitting after the last numeric channel.
        std::vector<std::string> fields;
        auto split = [&](size_t count)
        {
            fields.clear();
            bool quoted = false;
            size_t begin = 0;
            for (size_t i = 0; i <= line.size(); ++i)
            {
                if (i < line.size() && line[i] == '"') quoted = !quoted;
                if (!quoted && (i == line.size() || line[i] == ','))
                {
                    fields.emplace_back(line.substr(begin, i - begin));
                    if (fields.size() == count) return;
                    begin = i + 1;
                }
            }
            if (quoted) throw std::runtime_error("Invalid replay quoting");
        };
        split(std::string::npos);
        std::map<std::string, size_t> columns;
        for (size_t i = 0; i < fields.size(); ++i) columns.emplace(fields[i], i);
        auto read = [&](const char* name)
        {
            const auto& field = fields.at(columns.at(name));
            size_t used = 0;
            const float value = std::stof(field, &used);
            if (!std::isfinite(value) || used != field.size()) throw std::runtime_error("Invalid replay number");
            return value;
        };
        car::Simulation vehicle;
        int frame = 0;
        while (std::getline(file, line))
        {
            split(columns.at("physics_skeleton_json"));
            if (read("frame") != frame || fabsf(read("dt") - dt) > 0.000051f ||
                fabsf(read("time") - (frame + 1) * dt) > 0.5f * dt + 0.001f)
                throw std::runtime_error("Replay needs consecutive frames at the requested Hz");
            vehicle.ambient_temperature = read("air_c");
            vehicle.road_temperature = read("road_c");
            vehicle.ambient_pressure = read("pressure_pa");
            vehicle.air_density = read("air_density_kg_m3");
            vehicle.wind_velocity = PxVec3(read("wind_x_ms"), read("wind_y_ms"), read("wind_z_ms"));
            if (!(vehicle.ambient_pressure > 0 && vehicle.air_density > 0 && vehicle.wind_velocity.magnitudeSquared() <= 10000))
                throw std::runtime_error("Invalid replay environment");
            if (!frame)
            {
                auto start = *this;
                start.air = vehicle.ambient_temperature;
                start.road = vehicle.road_temperature;
                start.pressure = vehicle.ambient_pressure;
                start.wind = vehicle.wind_velocity;
                // A fresh playground spawn may still be falling. Preserve
                // its initial clearance instead of settling it a second time.
                const bool airborne = read("fl_tire_load") + read("fr_tire_load") +
                    read("rl_tire_load") + read("rr_tire_load") == 0;
                start.initialize(vehicle, preset, !airborne);
                if (airborne)
                    vehicle.set_assembly_pose(PxTransform(PxVec3(0, read("pos_y"), 0)));
                record(vehicle, "replay.csv");
            }
            if (columns.contains("abs_level"))
            {
                vehicle.set_abs_level(int(read("abs_level")));
                vehicle.set_tc_level(int(read("tc_level")));
                vehicle.set_stability_level(int(read("stability_level")));
                vehicle.set_steering_level(int(read("steering_level")));
                const int drive = int(read("active_drivetrain"));
                if (vehicle.active_drivetrain() != drive &&
                    (!vehicle.set_four_wheel_drive(drive == 2) || vehicle.active_drivetrain() != drive))
                    throw std::runtime_error("Replay drivetrain mismatch");
            }
            vehicle.set_throttle(read("target_throttle"));
            vehicle.set_brake(read("target_brake"));
            vehicle.set_steering(read("target_steering"), columns.contains("direct_rack") && read("direct_rack") != 0);
            vehicle.set_handbrake(read("target_handbrake"));
            step(vehicle);
            ++frame;
        }
        if (!frame || !file.eof()) throw std::runtime_error("Incomplete replay input");
    }

    struct stop_protocol
    {
        float target_ms;
        float approach_ms;
        int count;
        int rank; // ascending, zero for the mean
        bool crossing;
        bool cool_last;
        const char* trace;
    };

    static constexpr stop_protocol best_60    {60 * 0.44704f, 60 * 0.44704f + 3 * 0.44704f, 5, 1, true, false, "crossing_stops.csv"};
    static constexpr stop_protocol second_70  {70 * 0.44704f, 70 * 0.44704f + 3 * 0.44704f, 6, 2, false, true, "repeated_stops.csv"};
    static constexpr stop_protocol median_100 {100 * 0.44704f, 100 * 0.44704f + 3 * 0.44704f, 3, 2, false, false, "high_speed_stop.csv"};
    static constexpr stop_protocol median_70  {70 * 0.44704f, 80 * 0.44704f, 3, 2, true, false, "crossing_70.csv"};
    static constexpr stop_protocol mean_100kmh{100 / 3.6f, 105 / 3.6f, 10, 0, false, false, "ten_stops.csv"};

    // Keep tire wear, tread hot spots and rotor heat between stops.
    float repeated_stops(const car::car_preset& preset, std::ostream& out, const stop_protocol& protocol) const
    {
        constexpr float mph = 0.44704f;
        const float target = protocol.target_ms;
        const bool crossing = protocol.crossing;
        car::Simulation vehicle;
        initialize(vehicle, preset);
        std::ofstream log;
        if (!traces.empty())
        {
            log.open(traces / protocol.trace);
            log.exceptions(std::ios::badbit | std::ios::failbit);
            log << "stop,approach_m,entry_mph,distance_m,corrected_m,fl_entry_c,rl_entry_c,fl_exit_c,rl_exit_c,fl_tread_c,rl_tread_c,peak_slip_deg\n";
        }
        std::vector<float> distances(protocol.count, -1);
        float speed = 0;
        bool valid = true;
        const int count = protocol.count;
        for (int run = 0; run < count; ++run)
        {
            if (!valid) continue;
            vehicle.set_brake(0);
            float approach = 0;
            auto advance = [&]()
            {
                const float last = speed;
                speed = step(vehicle);
                approach += (last + speed) * 0.5f * dt;
            };
            // Leave enough speed for a clean lift before first pedal contact.
            const float approach_speed = protocol.approach_ms;
            vehicle.set_throttle(1);
            for (int i = 0; i * dt < 40 && speed < approach_speed; ++i) advance();
            if (protocol.cool_last && run == count - 1)
            {
                float pedal = 0;
                for (int i = 0; i * dt < 90 && approach < 1609.344f; ++i)
                {
                    const float error = approach_speed - speed;
                    pedal = PxClamp(pedal + error * dt * 0.1f, 0.0f, 1.0f);
                    vehicle.set_throttle(PxClamp(pedal + error * 0.2f, 0.0f, 1.0f));
                    advance();
                }
                if (approach < 1609.344f) { valid = false; continue; }
            }
            vehicle.set_throttle(0);
            if (crossing)
            {
                // Brake above the target and measure from the downward crossing.
                if (speed < approach_speed) { valid = false; continue; }
            }
            else
            {
                for (int i = 0; i * dt < 10 && speed > target + 0.25f * mph; ++i) advance();
                if (speed < target || speed > target + 0.5f * mph) { valid = false; continue; }
            }

            const auto& front = vehicle.get_wheel_state(car::front_left);
            const auto& rear = vehicle.get_wheel_state(car::rear_left);
            const float entry = speed, front_temp = front.brake_temp, rear_temp = rear.brake_temp;
            const float front_tread = front.thermal.avg_surface(), rear_tread = rear.thermal.avg_surface();
            float distance = 0, peak_slip = 0, at_target = -1;
            vehicle.set_brake(1);
            for (int i = 0; i * dt < 20 && speed > 0.1f / 3.6f; ++i)
            {
                const float last = speed;
                speed = step(vehicle);
                if (crossing && at_target < 0 && last >= target && speed < target)
                    at_target = distance + dt * (last + target) * 0.5f * (last - target) / (last - speed);
                distance += (last + speed) * 0.5f * dt;
                if (speed > 20 / 3.6f)
                {
                    const auto* body = vehicle.get_body();
                    const PxVec3 local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
                    peak_slip = PxMax(peak_slip, fabsf(atan2f(local.x, local.z)) * 180 / PxPi);
                }
            }
            valid = speed <= 0.1f / 3.6f && (!crossing || at_target >= 0);
            if (valid) distances[run] = crossing ? distance - at_target : distance * PxSqr(target / entry);
            if (log.is_open())
                log << run + 1 << ',' << approach << ',' << entry / mph << ',' << distance << ',' << distances[run]
                    << ',' << front_temp << ',' << rear_temp << ',' << front.brake_temp << ',' << rear.brake_temp
                    << ',' << front_tread << ',' << rear_tread << ',' << peak_slip << '\n';
        }
        for (int run = 0; run < count; ++run) out << ',' << distances[run];
        if (!valid) return -1;
        if (protocol.rank == 0)
        {
            float sum = 0;
            for (float distance : distances) sum += distance;
            return sum / count;
        }
        std::sort(distances.begin(), distances.end());
        return distances[protocol.rank - 1];
    }

    void count_near_lock(car::Simulation& vehicle, float speed, float (&seconds)[car::wheel_count]) const
    {
        if (speed < 20 / 3.6f) return;
        for (int i = 0; i < car::wheel_count; ++i)
        {
            const float tread_speed = fabsf(vehicle.get_wheel_angular_velocity(i)) * vehicle.get_wheel_effective_radius(i);
            if (vehicle.get_wheel_tire_load(i) > 0 && tread_speed <= 0.05f * speed) seconds[i] += dt;
        }
    }

    // Rebuild the car at each entry speed so heat and pressure from the faster
    // part of a shared stop cannot affect a lower-speed measurement.
    // Start from the assembled design pose on level ground, before any
    // settling. Measure the launch transient separately from the final ride.
    void parking_steer(const car::car_preset& preset) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        vehicle.set_manual_transmission(true);
        vehicle.shift_to_neutral();
        vehicle.set_brake(0.7f);
        vehicle.set_throttle(0.12f); // keep the neutral assembly awake
        record(vehicle, "parking_steer.csv");
        // Half a turn each way at 180 deg/s. Pause at each reversal to
        // distinguish stored patch twist from viscous steering resistance.
        const float stroke = 180.0f / car::Simulation::handwheel_lock_degrees;
        for (int i = 0; i * dt < 6; ++i)
        {
            const float t = i * dt;
            const float input = PxClamp(t - 0.5f, 0.0f, 1.0f) - PxClamp(t - 2.0f, 0.0f, 2.0f)
                              + PxClamp(t - 4.5f, 0.0f, 1.0f);
            vehicle.set_steering(stroke * input, true);
            step(vehicle);
            if (!(vehicle.get_body()->getLinearVelocity().magnitude() < 0.5f && vehicle.is_in_neutral()))
                throw std::runtime_error("Parking steer requires a stationary vehicle in neutral");
        }
    }

    void steering_sweep(car::Simulation& vehicle) const
    {
        // Check both linkages independently between the interpolation nodes.
        const auto& state = vehicle.get_multibody_state();
        const auto& cfg = vehicle.get_config();
        const auto& spec = vehicle.get_spec();
        const PxVec3 hubs[] = {vehicle.get_wheel_offset(car::front_left), vehicle.get_wheel_offset(car::front_right)};
        const car::suspension_pickups links[] = {
            car::resolve_pickups(spec.front_geometry, hubs[0], cfg.wheel_radius_for(car::front_left), true, cfg.wheelbase),
            car::resolve_pickups(spec.front_geometry, hubs[1], cfg.wheel_radius_for(car::front_right), true, cfg.wheelbase)
        };
        std::ofstream csv(traces / "steering_geometry.csv");
        csv << "fraction,travel_m,left_rad,right_rad,mean_rad,map_rad,inverse_fraction,tangent_model_rad\n";
        const int steps = 2 * state.rack_intervals;
        for (int i = -steps; i <= steps; ++i)
        {
            const float fraction = float(i) / steps;
            const float travel = state.rack_direction * state.rack_travel * fraction;
            float angle[2];
            for (int j = 0; j < 2; ++j)
            {
                PxTransform pose(PxIdentity);
                if (!car::solve_suspension_pose(links[j], hubs[j], 0, pose, travel))
                    throw std::runtime_error("Unreachable steering position");
                const auto axle = pose.q.getBasisVector0();
                angle[j] = atan2f(-axle.z, axle.x);
            }
            const float mean = (angle[0] + angle[1]) * 0.5f;
            const float mapped = vehicle.road_angle_from_rack(fraction);
            const float inverse = vehicle.rack_from_road_angle(mean);
            csv << fraction << ',' << travel << ',' << angle[0] << ',' << angle[1] << ',' << mean
                << ',' << mapped << ',' << inverse << ',' << atanf(fraction * tanf(spec.max_steer_angle)) << '\n';
            if (!(fabsf(mean - mapped) < 0.001f && fabsf(inverse - fraction) < 0.002f))
                throw std::runtime_error("Steering map disagrees with suspension kinematics");
        }
    }

    void static_ride(const car::car_preset& preset, std::ostream* summary = nullptr, const std::string& id = {}) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset, false);
        if (!traces.empty()) steering_sweep(vehicle);
        // Check before the first step, while all component offsets are at design ride.
        const auto& cfg = vehicle.get_config();
        const auto tensor = vehicle.get_assembled_inertia();
        const bool authored = vehicle.has_authored_inertia();
        const PxVec3 target_inertia = authored
            ? PxVec3(preset.inertia_xx, preset.inertia_yy, preset.inertia_zz)
            : car::estimate_vehicle_inertia(cfg.mass, cfg.length, cfg.width, cfg.height);
        const PxVec3 actual(tensor.column0.x, tensor.column1.y, tensor.column2.z);
        const PxVec3 products(tensor.column0.y, tensor.column0.z, tensor.column1.z);
        const PxVec3 expected_products = authored ? PxVec3(preset.inertia_xy, preset.inertia_xz, preset.inertia_yz) : PxVec3(0);
        const bool assembled = !authored || preset.inertia_is_assembled;
        if (!traces.empty())
        {
            std::ofstream inertia(traces / "inertia.csv");
            inertia << "source,mass_kg,length_m,width_m,height_m,target_pitch,target_yaw,target_roll,assembled_pitch,assembled_yaw,assembled_roll,xy,xz,yz\n"
                    << (authored ? (assembled ? "assembled" : "sprung") : "estimated")
                    << ',' << cfg.mass << ',' << cfg.length << ',' << cfg.width << ',' << cfg.height
                    << ',' << target_inertia.x << ',' << target_inertia.y << ',' << target_inertia.z
                    << ',' << actual.x << ',' << actual.y << ',' << actual.z
                    << ',' << products.x << ',' << products.y << ',' << products.z << '\n';
        }
        PxQuat axes;
        PxVec3 principal;
        if (!car::physical_inertia(tensor, principal, axes) ||
            (assembled && ((actual - target_inertia).magnitude() + (products - expected_products).magnitude() > 0.0001f * target_inertia.magnitude())))
            throw std::runtime_error("Invalid assembled inertia or mismatch at design ride");

        // A published CG height is relative to the road, not the chassis origin.
        // Sum the actual moving bodies on the flat test plane after tire deflection.
        auto cg_height = [&]()
        {
            double mass = 0, moment = 0;
            auto include = [&](const PxRigidBody* actor)
            {
                mass += actor->getMass();
                moment += actor->getMass() * actor->getGlobalPose().transform(actor->getCMassLocalPose().p).y;
            };
            include(vehicle.get_body());
            const auto& assembly = vehicle.get_multibody_state();
            for (int i = 0; i < assembly.actor_count; ++i) include(assembly.actors[i]);
            if (!(fabs(mass - cfg.mass) < 0.1 && std::isfinite(moment)))
                throw std::runtime_error("Invalid assembled mass or centre of gravity");
            return moment / mass;
        };
        const double design_cg = cg_height();
        const auto nominal = car::nominal_ride_pose(preset);
        const float road_y = nominal.ground_height(preset.center_of_mass_y, preset.center_of_mass_z);
        const PxVec3 local(preset.center_of_mass_x, preset.center_of_mass_y, preset.center_of_mass_z);
        const float expected_cg = vehicle.get_body()->getGlobalPose().transform(local).y;
        if (!(fabs(design_cg - expected_cg) < 0.0001 &&
              fabsf(nominal.local_height(road_y, local.z) - local.y) < 1e-6f))
            throw std::runtime_error("Assembled center of mass or ride transform disagrees with the preset");
        double settled_cg = 0;
        const float initial_y = vehicle.get_body()->getGlobalPose().p.y;
        float peak_speed = 0, peak_load[4] = {}, load[4] = {}, travel[4] = {};
        const int samples = int(2.0f / dt + 0.5f);
        const int window = PxMax(1, samples / 4);
        for (int n = 0; n < samples; ++n)
        {
            step(vehicle);
            peak_speed = PxMax(peak_speed, fabsf(vehicle.get_body()->getLinearVelocity().y));
            if (summary && n >= samples - window) settled_cg += cg_height() / window;
            for (int i = 0; i < 4; ++i)
            {
                const auto& corner = vehicle.get_multibody_state().corners[i];
                const float force = vehicle.get_wheel_tire_load(i);
                peak_load[i] = PxMax(peak_load[i], force);
                if (n >= samples - window)
                {
                    load[i] += force / window;
                    travel[i] += (corner.shock_design_length - corner.shock_length) / (window * corner.design_motion_ratio);
                }
            }
        }
        std::ofstream csv;
        if (!traces.empty()) csv.open(traces / "static_ride.csv");
        if (csv.is_open()) csv << "corner,design_load_n,settled_load_n,peak_load_n,preload_n,wheel_rate_n_m,travel_mm,initial_y_m,settled_y_m,peak_vertical_m_s\n";
        float rates[4] = {};
        const char* names[] = {"fl", "fr", "rl", "rr"};
        for (int i = 0; i < 4; ++i)
        {
            const auto& c = vehicle.get_multibody_state().corners[i];
            const float front = vehicle.get_weight_distribution_front();
            const float target = vehicle.get_config().mass * 9.81f * 0.5f * (i < 2 ? front : 1 - front);
            const float preload = c.shock_stiffness * (c.shock_rest_length - c.shock_design_length) * c.design_motion_ratio;
            const float rate = c.shock_stiffness * PxSqr(c.design_motion_ratio);
            const float frequency = i < 2 ? preset.front_spring_freq : preset.rear_spring_freq;
            const float expected_rate = vehicle.supported_corner_mass(i) * PxSqr(PxTwoPi * frequency);
            if (!(fabsf(rate - expected_rate) < 0.001f * expected_rate &&
                  fabsf(preload - vehicle.supported_corner_mass(i) * 9.81f) < 0.001f * target &&
                  std::isfinite(load[i]) && std::isfinite(travel[i])))
                throw std::runtime_error("Wheel rate, preload or settled suspension state invalid");
            rates[i] = rate;
            if (csv.is_open())
                csv << names[i] << ',' << target << ',' << load[i] << ',' << peak_load[i] << ',' << preload
                    << ',' << rate << ',' << travel[i] * 1000
                    << ',' << initial_y << ',' << vehicle.get_body()->getGlobalPose().p.y << ',' << peak_speed << '\n';
        }
        if (summary)
        {
            const float total = load[0] + load[1] + load[2] + load[3];
            if (!(total > 0 && settled_cg > 0))
                throw std::runtime_error("Invalid settled vehicle");
            *summary << id << ',' << cfg.mass << ',' << preset.center_of_mass_y << ',' << design_cg << ',' << settled_cg
                     << ',' << vehicle.get_weight_distribution_front() << ',' << (load[0] + load[1]) / total
                     << ',' << actual.x << ',' << actual.y << ',' << actual.z
                     << ',' << 0.5f * (rates[0] + rates[1]) << ',' << 0.5f * (rates[2] + rates[3]) << std::endl;
        }
    }

    void individual_stops(const car::car_preset& preset, std::ostream& out) const
    {
        std::ofstream csv;
        if (!traces.empty())
        {
            csv.exceptions(std::ios::badbit | std::ios::failbit);
            csv.open(traces / "individual_stops.csv");
            csv << "target_kmh,entry_kmh,distance_m,fl_brake_c,rl_brake_c,fl_tread_c,rl_tread_c,first_abs_s,all_abs_s,peak_decel_0_5s_g,peak_decel_time_s";
            for (const auto* wheel : {"fl", "fr", "rl", "rr"})
                csv << ',' << wheel << "_near_lock_s," << wheel << "_mean_loss_mm," << wheel << "_max_loss_mm";
            csv << '\n';
        }
        float distances[9];
        for (float& distance : distances) distance = -1;
        for (int kmh = 60; kmh <= 220; kmh += 20)
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            vehicle.set_throttle(1);
            float speed = 0;
            const float target = kmh / 3.6f;
            for (int i = 0; i * dt < 40 && speed < target + 5 / 3.6f; ++i) speed = step(vehicle);
            if (speed <= target) break;
            vehicle.set_throttle(0);
            for (int i = 0; i * dt < 10 && speed > target; ++i) speed = step(vehicle);
            if (speed > target || target - speed > 0.1f) continue;
            const auto& front = vehicle.get_wheel_state(car::front_left);
            const auto& rear = vehicle.get_wheel_state(car::rear_left);
            const float entry = speed, front_brake = front.brake_temp, rear_brake = rear.brake_temp;
            const float front_tread = front.thermal.avg_surface(), rear_tread = rear.thermal.avg_surface();
            vehicle.set_brake(1);
            float distance = 0, first_abs = -1, all_abs = -1, peak_decel = 0, peak_time = -1;
            float near_lock[car::wheel_count] = {};
            bool regulated[car::wheel_count] = {};
            for (int i = 0; i * dt < 20 && speed > 0.1f / 3.6f; ++i)
            {
                const float last = speed;
                speed = step(vehicle);
                count_near_lock(vehicle, last, near_lock);
                const float elapsed = (i + 1) * dt;
                bool all = true;
                for (int w = 0; w < car::wheel_count; ++w)
                {
                    regulated[w] |= vehicle.is_abs_active(w);
                    all &= regulated[w];
                }
                if (first_abs < 0 && vehicle.is_abs_active_any()) first_abs = elapsed;
                if (all_abs < 0 && all) all_abs = elapsed;
                const float decel = -vehicle.get_longitudinal_accel() / 9.80665f;
                if (elapsed <= 0.5f && decel > peak_decel)
                {
                    peak_decel = decel;
                    peak_time = elapsed;
                }
                distance += (last + speed) * 0.5f * dt;
            }
            const int index = (kmh - 60) / 20;
            if (speed <= 0.1f / 3.6f) distances[index] = distance;
            if (!csv.is_open()) continue;
            csv << kmh << ',' << entry * 3.6f << ',' << distances[index]
                << ',' << front_brake << ',' << rear_brake << ',' << front_tread << ',' << rear_tread << ',' << first_abs << ',' << all_abs << ',' << peak_decel << ',' << peak_time;
            for (int i = 0; i < car::wheel_count; ++i)
            {
                const auto& wheel = vehicle.get_wheel_state(i);
                csv << ',' << near_lock[i] << ',' << 1000 * car::tread_loss(wheel.wear)
                    << ',' << 1000 * car::tread_loss(wheel.peak_wear());
            }
            csv << '\n';
        }
        for (float distance : distances) out << ',' << distance;
    }

    // One independent high-speed stop. Unreachable speeds stay unavailable.
    void braking_curve(const car::car_preset& preset, std::ostream& out) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        record(vehicle, "braking_curve.csv");
        const auto& aero = vehicle.get_aero_debug();
        const bool default_stations = preset.aero_center_front_z == 0 && preset.aero_center_rear_z == 0;
        const float front_z = default_stations ? (vehicle.get_wheel_offset(car::front_left).z + vehicle.get_wheel_offset(car::front_right).z) * 0.5f : preset.aero_center_front_z;
        const float rear_z = default_stations ? (vehicle.get_wheel_offset(car::rear_left).z + vehicle.get_wheel_offset(car::rear_right).z) * 0.5f : preset.aero_center_rear_z;
        if (!aero.valid || fabsf((aero.front_aero_pos - aero.rear_aero_pos).magnitude() - fabsf(front_z - rear_z)) > 1e-4f)
            throw std::runtime_error("Incorrect aerodynamic force spacing");
        vehicle.set_throttle(1);
        float speed = 0, t200 = -1;
        for (int i = 0; i * dt < 40 && speed < 215 / 3.6f; ++i)
        {
            const float last = speed;
            speed = step(vehicle);
            if (t200 < 0 && last < 200 / 3.6f && speed >= 200 / 3.6f)
                t200 = (i + (200 / 3.6f - last) / (speed - last)) * dt;
        }
        vehicle.set_throttle(0);
        for (int i = 0; i < int(0.5f / dt + 0.5f); ++i) speed = step(vehicle);
        vehicle.set_brake(1);
        float distance = 0;
        float start[7];
        for (float& s : start) s = -1;
        for (int i = 0; i * dt < 20 && speed > 0.1f / 3.6f; ++i)
        {
            const float last = speed;
            speed = step(vehicle);
            for (int j = 0; j < 7; ++j)
            {
                const float target = (80 + j * 20) / 3.6f;
                if (start[j] < 0 && last >= target && speed < target)
                    start[j] = distance + dt * (last + target) * 0.5f * (last - target) / (last - speed);
            }
            distance += (last + speed) * 0.5f * dt;
        }
        out << ',' << t200;
        for (float s : start) out << ',' << (s >= 0 && speed <= 0.1f / 3.6f ? distance - s : -1.0f);
    }

    void grade_hold(const car::car_preset& preset) const
    {
        std::ofstream csv(traces / "grade_hold.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "grade_x,grade_z,settle_mm,drift_mm,peak_speed_mm_s,max_load_step_n,locked_frames,sleep_before_release,release_travel_m\n";
        const PxVec3 gravity = params.scene->getGravity();
        for (PxVec3 grade : {PxVec3(0, -1, -0.1f), PxVec3(0, -1, 0.1f), PxVec3(0.1f, -1, 0)})
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            vehicle.set_manual_transmission(true);
            vehicle.set_brake(0.7f);
            vehicle.shift_to_neutral();
            // Keep the assembly awake without applying drive torque.
            vehicle.set_throttle(0.12f);
            const int second = static_cast<int>(1 / dt + 0.5f);
            for (int i = 0; i < second; ++i) step(vehicle);
            auto* body = vehicle.get_body();
            const auto start = body->getGlobalPose().p;
            auto settled = start;
            float peak = 0, load_step = 0;
            float last_load[car::wheel_count] = {};
            int locked = 0;
            params.scene->setGravity(gravity.magnitude() * grade.getNormalized());
            for (int i = 0; i < 5 * second; ++i)
            {
                const float speed = step(vehicle);
                if (i < 2 * second) settled = body->getGlobalPose().p;
                else peak = PxMax(peak, speed);
                for (int j = 0; j < car::wheel_count; ++j)
                {
                    const float load = vehicle.get_wheel_state(j).tire_load;
                    if (i >= 2 * second) load_step = PxMax(load_step, fabsf(load - last_load[j]));
                    last_load[j] = load;
                }
                if (body->isSleeping() || vehicle.get_current_gear() != 1)
                    throw std::runtime_error("Grade test requires an awake vehicle in neutral");
                if (body->getRigidDynamicLockFlags() & (PxRigidDynamicLockFlag::eLOCK_LINEAR_X | PxRigidDynamicLockFlag::eLOCK_LINEAR_Z))
                    ++locked;
            }
            const auto end = body->getGlobalPose().p;
            vehicle.set_throttle(0);
            for (int i = 0; i < 8 * second && !body->isSleeping(); ++i) step(vehicle);
            const bool asleep = body->isSleeping();
            const auto release = body->getGlobalPose().p;
            vehicle.set_brake(0);
            for (int i = 0; i < second; ++i) step(vehicle);
            const float travel = (body->getGlobalPose().p - release).dot(PxVec3(grade.x, 0, grade.z).getNormalized());
            params.scene->setGravity(gravity);
            auto horizontal_mm = [](PxVec3 v) { return 1000 * sqrtf(v.x * v.x + v.z * v.z); };
            if (locked || (grade.z != 0 && !(travel > 0)))
                throw std::runtime_error("Grade hold locked the chassis or failed to release");
            csv << grade.x << ',' << grade.z << ',' << horizontal_mm(settled - start) << ','
                << horizontal_mm(end - settled) << ',' << peak * 1000 << ',' << load_step << ',' << locked << ',' << asleep << ',' << travel << '\n';
        }
    }

    // Prescribe relative airflow in body axes for each sample. This tests
    // aerodynamic coefficients independently of driver and tire response.
    void wind_sweep(const car::car_preset& preset) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        std::ofstream out(traces / "wind_sweep.csv");
        out << "speed_ms,yaw_deg,side_n,drag_n,cy,cd,cy_per_deg\n";
        for (float speed : {20.0f, 40.0f})
        {
            for (int angle : {-90, -15, -10, -5, -1, 0, 1, 5, 10, 15, 90})
            {
                auto* body = vehicle.get_body();
                // Isolate steady flow from rotation left by preceding samples.
                // Avoid waking the body on the first gust.
                if (!body->isSleeping()) body->setAngularVelocity(PxVec3(0));
                const auto rotation = body->getGlobalPose().q;
                const float yaw = angle * PxPi / 180;
                const PxVec3 flow(speed * sinf(yaw), 0, speed * cosf(yaw));
                vehicle.wind_velocity = body->getLinearVelocity() - rotation.rotate(flow);
                step(vehicle);
                const auto& aero = vehicle.get_aero_debug();
                const auto resistance = -rotation.rotateInv(aero.drag_force + aero.side_force);
                const float reference = 0.5f * vehicle.air_density * speed * speed * vehicle.get_spec().frontal_area;
                if (!(aero.valid && reference > 0 && resistance.isFinite() && resistance.dot(flow) >= 0 &&
                      (aero.velocity - rotation.rotate(flow)).magnitude() < 0.001f))
                    throw std::runtime_error("Invalid wind sweep");
                const float cy = resistance.x / reference;
                out << speed << ',' << angle << ',' << resistance.x << ',' << resistance.z << ',' << cy
                    << ',' << resistance.z / reference << ',' << (angle ? cy / angle : 0) << '\n';
            }
        }
        if (!out) throw std::runtime_error("Cannot write wind sweep");

        // Make the flow axial at mid-wheelbase. Opposite lateral velocities
        // must produce a pure couple, even with an offset chassis mass.
        const auto& spec = vehicle.get_spec();
        if (!spec.yaw_aero_enabled || spec.side_area <= 0 || spec.yaw_side_force_coeff <= 0) return;
        std::ofstream spin(traces / "wind_rotation.csv");
        spin << "yaw_rad_s,center_y_m,front_n,rear_n,yaw_nm,expected_nm\n";
        for (float rate : {-1.0f, 1.0f})
        {
            auto* body = vehicle.get_body();
            const auto pose = body->getGlobalPose();
            const auto right = pose.q.rotate(PxVec3(1, 0, 0));
            const auto omega = pose.q.rotate(PxVec3(0, rate, 0));
            const float z = 0.25f * (vehicle.get_wheel_offset(0).z + vehicle.get_wheel_offset(1).z +
                                     vehicle.get_wheel_offset(2).z + vehicle.get_wheel_offset(3).z);
            const auto arm = pose.q.rotate(PxVec3(0, 0, z) - body->getCMassLocalPose().p);
            body->setAngularVelocity(omega);
            vehicle.wind_velocity = body->getLinearVelocity() + omega.cross(arm) - pose.q.rotate(PxVec3(0, 0, 20));
            step(vehicle);
            const auto& aero = vehicle.get_aero_debug();
            const float radius_sq = PxSqr(vehicle.get_config().length) / 12;
            const float expected = -0.5f * vehicle.air_density * spec.side_area * spec.yaw_side_force_coeff *
                                   rate * radius_sq * sqrtf(400 + radius_sq * rate * rate);
            const float y = pose.transformInv(aero.position).y;
            spin << rate << ',' << y << ',' << aero.side_load[0].dot(right) << ',' << aero.side_load[1].dot(right)
                 << ',' << aero.side_yaw_nm << ',' << expected << '\n';
            if (!(aero.side_force.magnitude() < 0.02f && fabsf(aero.side_yaw_nm - expected) < 0.02f &&
                  rate * aero.side_yaw_nm < 0))
                throw std::runtime_error("Incorrect side-force couple under pure yaw");
        }
        if (!spin) throw std::runtime_error("Cannot write rotation sweep");
    }

    // Isolate losses from the engine map and shift schedule. The driver
    // supplies no torque after the initial free-rolling state at 75 mph.
    void coastdown(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        vehicle.set_manual_transmission(true);
        // Select directly at rest. Shift timers do not advance during sleep.
        vehicle.set_active_gear(1);
        vehicle.wake_vehicle_assembly();

        constexpr float mph = 0.44704f;
        constexpr float initial = 75 * mph;
        const PxVec3 velocity(0, 0, initial);
        auto* body = vehicle.get_body();
        body->setLinearVelocity(velocity);
        const auto& assembly = vehicle.get_multibody_state();
        for (int i = 0; i < assembly.actor_count; ++i)
            if (auto* actor = assembly.actors[i]) actor->setLinearVelocity(velocity);
        for (int i = 0; i < car::wheel_count; ++i)
            vehicle.set_wheel_angular_velocity(i, initial / vehicle.get_wheel_effective_radius(i));

        const double mass = vehicle.get_config().mass;
        auto energy = [&](double speed)
        {
            double twice = mass * speed * speed;
            for (int i = 0; i < car::wheel_count; ++i)
            {
                const double omega = vehicle.get_wheel_angular_velocity(i);
                twice += vehicle.get_wheel_inertia(i) * omega * omega;
            }
            return 0.5 * twice;
        };
        double speed = initial, joules = energy(speed);
        // Use the same neutral coast for every band. Integrate work over
        // distance, clipping each time step at the two speed crossings.
        int tick = 0;
        for (int center : {65, 60, 50, 40, 30, 20})
        {
            const double upper = (center + 1) * mph, lower = (center - 1) * mph;
            double distance = 0, duration = 0, loss = 0, drag = 0, rolling = 0;
            while (tick * dt < 150 && speed > lower)
            {
                const double previous = speed, before = joules;
                speed = step(vehicle);
                joules = energy(speed);
                ++tick;
                if (!vehicle.is_in_neutral() || vehicle.get_throttle() > 0 || vehicle.get_brake() > 0)
                    throw std::runtime_error("Powered or braked coastdown");
                if (previous >= upper && speed >= upper) continue;
                const double start = previous > upper ? (previous - upper) / (previous - speed) : 0;
                const double end = speed < lower ? (previous - lower) / (previous - speed) :
                    (speed > upper ? (previous - upper) / (previous - speed) : 1);
                const double elapsed = dt * (end - start);
                const double ds = elapsed * (previous + 0.5 * (start + end) * (speed - previous));
                duration += elapsed;
                distance += ds;
                loss += (before - joules) * (end - start);
                const auto& aero = vehicle.get_aero_debug();
                if (aero.valid) drag -= ds * aero.drag_force.dot(body->getLinearVelocity().getNormalized());
                for (int i = 0; i < car::wheel_count; ++i)
                {
                    const auto& wheel = vehicle.get_wheel_state(i);
                    rolling += elapsed * wheel.force_debug.rolling_torque.magnitude() * fabsf(wheel.angular_velocity);
                }
            }
            out << id << ',' << mass << ',' << center;
            if (speed <= lower && distance > 0 && duration > 0)
                out << ',' << duration << ',' << distance << ',' << loss / distance << ',' << drag / distance << ',' << rolling / distance;
            else
                out << ",-1,-1,-1,-1,-1";
            out << ',' << constant_rolling << ',' << 1 / dt << ',' << air << ',' << road << ',' << pressure
                << ',' << wind.x << ',' << wind.y << ',' << wind.z << '\n';
        }
    }

    void measure(const car::car_preset& preset, std::ostream& out) const
    {
        constexpr float mph = 0.44704f;
        constexpr float hundred = 100.0f / 3.6f;
        float t60 = -1, t100 = -1, d70 = -1, d100 = -1, coast = -1;
        float brake_entry = -1, d60_kmh = -1, d120_kmh = -1;
        float kw, rpm, torque, torque_rpm;
        float near_lock[car::wheel_count] = {};
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            check_brush_relaxation(vehicle);
            const float front = vehicle.get_wheel_tire_load(car::front_left) + vehicle.get_wheel_tire_load(car::front_right);
            const float rear = vehicle.get_wheel_tire_load(car::rear_left) + vehicle.get_wheel_tire_load(car::rear_right);
            const auto tensor = vehicle.get_assembled_inertia();
            out << ',' << car::hot_tire_pressure(vehicle.get_spec(), car::front_left, 20, 0) * 100
                << ',' << car::hot_tire_pressure(vehicle.get_spec(), car::rear_left, 20, 0) * 100 << ',' << vehicle.get_config().mass
                << ',' << (front + rear > 0 ? front / (front + rear) : -1)
                << ',' << tensor.column0.x << ',' << tensor.column2.z;
            record(vehicle, "straight.csv");
            vehicle.get_peak_output(kw, rpm, torque, torque_rpm);
            if (!traces.empty())
            {
                tire_sweep(vehicle);
                reference_tire_sweep();
                lateral_response(vehicle);
                reference_lateral_response();
                longitudinal_response(vehicle);
            }
            vehicle.set_throttle(1);
            float speed = 0;
            // Allow for the lift before brake application in km77's 130–140 km/h window.
            constexpr float approach = 135.0f / 3.6f;
            for (int i = 0; i * dt < 40 && speed < approach; ++i)
            {
                const float last = speed;
                speed = step(vehicle);
                auto crossing = [&](float target, float& time)
                {
                    if (time < 0 && last < target && speed >= target)
                        time = (i + (target - last) / (speed - last)) * dt;
                };
                crossing(60 * mph, t60);
                crossing(hundred, t100);
            }
            vehicle.set_throttle(0);
            // Record in-gear lift-off separately and leave room for pedal take-up.
            if (speed >= approach)
            {
                const float initial = speed;
                const int steps = int(0.5f / dt + 0.5f);
                for (int i = 0; i < steps; ++i) speed = step(vehicle);
                coast = (initial - speed) / (steps * dt);
            }
            brake_entry = speed * 3.6f;
            vehicle.set_brake(1);
            float distance = 0;
            for (int i = 0; i * dt < 15 && speed > 0.1f / 3.6f; ++i)
            {
                const float last = speed;
                speed = step(vehicle);
                auto crossing = [&](float target, float& start)
                {
                    if (start < 0 && last >= target && speed < target)
                        start = distance + dt * (last + target) * 0.5f * (last - target) / (last - speed);
                };
                // Wheel readings are captured at the start of this step.
                // Count near-lock separately per tire, excluding the final crawl.
                if (last <= 70 * mph) count_near_lock(vehicle, last, near_lock);
                crossing(70 * mph, d70);
                crossing(hundred, d100);
                crossing(60 / 3.6f, d60_kmh);
                crossing(120 / 3.6f, d120_kmh);
                distance += (last + speed) * 0.5f * dt;
            }
            d70 = d70 >= 0 && speed <= 0.1f / 3.6f ? distance - d70 : -1;
            d100 = d100 >= 0 && speed <= 0.1f / 3.6f ? distance - d100 : -1;
            d60_kmh = d60_kmh >= 0 && speed <= 0.1f / 3.6f ? distance - d60_kmh : -1;
            d120_kmh = d120_kmh >= 0 && speed <= 0.1f / 3.6f ? distance - d120_kmh : -1;
            check_axle_pressures(vehicle);
        }
        out << ',' << kw << ',' << torque << ',' << t60 << ',' << t100 << ',' << d70 << ',' << d100 << ',' << coast;
        // Closed-loop steering sweep at rising lock. Report only windows with
        // measured path radius near the 300 ft diameter road-test circle.
        for (float sign : {1.0f, -1.0f})
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            record(vehicle, sign > 0 ? "right.csv" : "left.csv");
            vehicle.get_spec().assists.steering_speed_reduction = 0;
            vehicle.set_throttle(1);
            float speed = 0, best = -1;
            for (int i = 0; i * dt < 30 && speed < 11; ++i) speed = step(vehicle);
            const int steps = int(1.0f / dt + 0.5f);
            float steering = 0.1f, pedal = 0.18f;
            constexpr float radius = 45.72f;
            for (int window = 0; window < 23; ++window)
            {
                const PxVec3 start = vehicle.get_body()->getLinearVelocity();
                float distance = 0;
                for (int i = 0; i < steps; ++i)
                {
                    const float target = 11 + 0.65f * (window + i * dt);
                    const float yaw = vehicle.get_body()->getAngularVelocity().y * sign;
                    const float yaw_error = speed / radius - yaw;
                    steering = PxClamp(steering + yaw_error * dt * 1.5f, 0.0f, 0.8f);
                    pedal = PxClamp(pedal + (target - speed) * dt * 0.14f, 0.0f, 1.0f);
                    vehicle.set_steering(sign * PxClamp(steering + yaw_error * 0.2f, 0.0f, 0.8f));
                    vehicle.set_throttle(PxClamp(pedal + (target - speed) * 0.2f, 0.0f, 1.0f));
                    speed = step(vehicle);
                    distance += speed * dt;
                }
                const PxVec3 end = vehicle.get_body()->getLinearVelocity();
                const float delta = sign * atan2f(start.z * end.x - start.x * end.z, start.x * end.x + start.z * end.z);
                if (delta > 0 && fabsf(distance / delta - radius) < radius * 0.05f && window > 1)
                    best = PxMax(best, distance * delta / (9.80665f * PxSqr(steps * dt)));
                if (speed < 8 || steering > 0.65f) break;
            }
            out << ',' << best;
        }
        if (traces.empty())
        {
            reversal(preset, out, false);
        }
        else
        {
            std::ofstream recovery(traces / "recovery.csv");
            recovery << "driver,entry_kmh,heading_deg,settled_s,exit_kmh,tail_slip_deg,tail_yaw_rad_s\n";
            reversal(preset, out, false, &recovery);
            reversal(preset, out, true, &recovery);
            if (!recovery) throw std::runtime_error("Cannot write recovery results");
            wind_sweep(preset);
        }
        handbrake_turn(preset, 0.15f, "handbrake_short.csv", out);
        handbrake_turn(preset, 0.32f, "handbrake_long.csv", out);
        handbrake_turn(preset, 0.32f, "handbrake_direct.csv", out, steering_test::direct);
        handbrake_turn(preset, 0.32f, "handbrake_recovery.csv", out, steering_test::recovery);
        handbrake_turn(preset, 0.32f, "handbrake_early.csv", out, steering_test::early);
        out << ',' << rolling_start(preset);
        staged_start(preset, out);
        for (float sign : {1.0f, -1.0f}) out << ',' << skidpad(preset, sign);
        passing_data low, high;
        constexpr float mph_30 = 30 * mph, mph_50 = 50 * mph, mph_70 = 70 * mph;
        out << ',' << passing(preset, mph_30, mph_50, "passing_30.csv", low)
            << ',' << passing(preset, mph_50, mph_70, "passing_50.csv", high);
        for (const auto& run : {low, high})
            out << ',' << run.gear << ',' << run.rpm << ',' << run.lowest_gear << ',' << run.speed_loss;
        for (float seconds : near_lock) out << ',' << (d70 >= 0 ? seconds : -1.0f);
        braking_curve(preset, out);
        const float second_best = repeated_stops(preset, out, second_70);
        out << ',' << second_best;
        const float median = repeated_stops(preset, out, median_100);
        out << ',' << median;
        for (int g = 2; g < car::max_gears; ++g)
            out << ',' << (g < preset.gear_count ? preset.overall_ratio(g) : 0.0f);
        individual_stops(preset, out);
        out << ',' << brake_entry << ',' << d60_kmh << ',' << d120_kmh;
        const float best = repeated_stops(preset, out, best_60);
        out << ',' << best;
        passing_data third, sixth;
        const float time3 = passing(preset, 30 / 3.6f, 60 / 3.6f, "third_30kmh.csv", third, 3);
        const float time6 = passing(preset, 70 / 3.6f, 140 / 3.6f, "sixth_70kmh.csv", sixth, 6);
        out << ',' << time3 << ',' << sixth.at90 << ',' << sixth.at120 << ',' << time6;
#ifdef SPARTAN_VALIDATION_CONTACT
        out << ',' << SPARTAN_VALIDATION_CONTACT;
#else
        out << ",0";
#endif
        out << ',' << constant_rolling << ',' << 1 / dt << ',' << temperature << ',' << air << ',' << road << ',' << pressure
            << ',' << wind.x << ',' << wind.y << ',' << wind.z;
        if (!traces.empty())
        {
            static_ride(preset);
            parking_steer(preset);
            grade_hold(preset);
            launch_sweep(preset);
            tread_response();
            handwheel_dwell(preset);
        }
        out << std::endl;
    }

    struct passing_data
    {
        float at90 = -1, at120 = -1;
        int gear = -1, lowest_gear = -1;
        float rpm = -1, speed_loss = -1;
    };

    // Approach under power and settle before applying any measured test input.
    bool cruise(car::Simulation& vehicle, const car::car_preset& preset, float start, int gear, float& speed,
        float hold = 0.5f) const
    {
        speed = 0;
        vehicle.set_throttle(0.55f);
        // Give the partial-throttle approach the same time budget as the
        // timed pull. Approach time never contributes to the measurement.
        for (int i = 0; i * dt < 40 && speed < start - 0.5f; ++i) speed = step(vehicle);
        if (speed < start - 0.5f) return false;
        if (preset.manual_transmission)
        {
            vehicle.set_manual_transmission(true);
            vehicle.set_active_gear(gear);
            vehicle.begin_shift(1);
        }
        float trim = 0, settled = 0;
        for (int i = 0; i * dt < 20 && settled < hold; ++i)
        {
            const float error = start - speed;
            // Set the cruise controller bandwidth in seconds. The same
            // pedal gain in first and sixth excites the driveline in low gears.
            const float ratio = preset.overall_ratio(vehicle.get_current_gear());
            const float accel = preset.engine_peak_torque * ratio * preset.drivetrain_efficiency /
                (vehicle.get_config().mass * vehicle.get_driven_wheel_radius());
            constexpr float response = 1.0f;
            const float gain = 1 / (response * PxMax(accel, 0.1f));
            trim = PxClamp(trim + gain * error * dt / response, 0.0f, 1.0f);
            vehicle.set_throttle(PxClamp(trim + 2 * gain * error, 0.0f, 1.0f));
            speed = step(vehicle);
            const bool ready = !vehicle.get_is_shifting() && vehicle.get_clutch() >= 0.99f &&
                (!preset.manual_transmission || vehicle.get_current_gear() == gear);
            settled = ready && fabsf(speed - start) < 0.1f * 0.44704f ? settled + dt : 0;
        }
        return settled >= hold;
    }

    // Replay only the handwheel column. The measured speed, yaw and body
    // motion are reserved for the independent comparison after the run.
    void steering_trace(const car::car_preset& preset, const fs::path& path, float entry_kmh, int gear) const
    {
        if (!preset.manual_transmission || gear < 1 || gear >= preset.gear_count - 1 || !(entry_kmh > 0 && entry_kmh <= 300))
            throw std::runtime_error("Steering trace requires an available manual gear and a valid entry speed");
        std::ifstream file(path);
        std::string line;
        if (!std::getline(file, line) || line.rfind("run,time_s,handwheel_deg,", 0) != 0)
            throw std::runtime_error("Expected run,time_s,handwheel_deg as first three columns");
        struct sample { float t, angle; };
        std::map<int, std::vector<sample>> runs;
        constexpr float lock = car::Simulation::handwheel_lock_degrees;
        while (std::getline(file, line))
        {
            int id;
            sample s;
            char separator;
            if (std::sscanf(line.c_str(), "%d,%f,%f%c", &id, &s.t, &s.angle, &separator) != 4 || separator != ',' ||
                id < 1 || !(s.t >= 0 && s.t <= 120 && fabsf(s.angle) <= lock))
                throw std::runtime_error("Invalid steering trace sample");
            auto& series = runs[id];
            if (series.empty() ? s.t != 0 : s.t <= series.back().t)
                throw std::runtime_error("Trace times must increase from zero in each run");
            series.push_back(s);
        }
        if (!file.eof() || runs.empty()) throw std::runtime_error("Missing steering trace");
        const auto destination = traces / "steering_trace.csv";
        if (fs::exists(destination)) throw std::runtime_error("Use a fresh steering trace directory");
        std::ofstream csv(destination);
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "run,time_s,handwheel_deg,speed_kmh,yaw_deg_s,lateral_g,roll_deg,pitch_deg,heave_mm,"
               "rack_fraction,gear,throttle,stability_active,mass_kg\n";
        for (const auto& [id, series] : runs)
        {
            if (series.size() < 2) throw std::runtime_error("Steering run has fewer than two samples");
            car::Simulation vehicle;
            initialize(vehicle, preset);
            float speed;
            if (!cruise(vehicle, preset, entry_kmh / 3.6f, gear + 1, speed, 3.0f))
                throw std::runtime_error("Could not stabilize steering test entry");
            const float pedal = vehicle.get_throttle();
            vehicle.set_throttle(pedal);
            const auto* body = vehicle.get_body();
            constexpr float degrees = 180 / PxPi;
            const auto level = body->getGlobalPose();
            const float roll0 = asinf(level.q.getBasisVector0().y);
            const float pitch0 = asinf(level.q.getBasisVector2().y);
            size_t next = 1;
            // The published window can start partway into the steer. Reach
            // its first command smoothly before the clock starts.
            const int lead = static_cast<int>(ceilf(0.5f / dt));
            const int last = static_cast<int>(ceilf(series.back().t / dt - 1e-4f));
            for (int i = -lead; i <= last; ++i)
            {
                const float t = i * dt;
                while (next + 1 < series.size() && t > series[next].t) ++next;
                const auto a = series[next - 1], b = series[next];
                const float angle = i < 0 ? a.angle * (i + lead) / lead :
                    a.angle + (b.angle - a.angle) * PxMin(1.0f, (t - a.t) / (b.t - a.t));
                const auto pose = body->getGlobalPose();
                const auto before = body->getLinearVelocity();
                const float yaw = body->getAngularVelocity().y;
                const float rack = vehicle.get_rack_fraction();
                const float entry = speed;
                vehicle.set_steering(angle / lock, true);
                speed = step(vehicle);
                if (i < 0) continue;
                const float input = vehicle.get_steering();
                const float drive = copysignf(powf(fabsf(input), preset.steering_linearity), input) * lock;
                if (fabsf(drive - angle) > 0.01f || vehicle.get_current_gear() != gear + 1)
                    throw std::runtime_error("Steering trace exceeds handwheel rate or gear changed");
                const auto forward = pose.q.getBasisVector2();
                const auto right = PxVec3(forward.z, 0, -forward.x).getNormalized();
                const float lateral = (body->getLinearVelocity() - before).dot(right) / (9.80665f * dt);
                csv << id << ',' << t << ',' << drive << ',' << entry * 3.6f << ',' << yaw * degrees
                    << ',' << lateral << ',' << (asinf(pose.q.getBasisVector0().y) - roll0) * degrees
                    << ',' << (asinf(forward.y) - pitch0) * degrees << ',' << (pose.p.y - level.p.y) * 1000
                    << ',' << rack << ',' << gear << ',' << pedal << ',' << vehicle.get_assist_state().stability_active
                    << ',' << vehicle.get_config().mass << '\n';
            }
        }
    }

    // Manual cars stay in the requested gear. Automatics can kick down.
    float passing(const car::car_preset& preset, float start, float finish, const char* trace,
        passing_data& run, int fixed_gear = 0) const
    {
        if (fixed_gear && (!preset.manual_transmission || fixed_gear + 1 >= preset.gear_count)) return -1;
        car::Simulation vehicle;
        initialize(vehicle, preset);
        record(vehicle, trace);
        const int top = fixed_gear ? fixed_gear + 1 : preset.gear_count - 1;
        float speed;
        if (!cruise(vehicle, preset, start, top, speed)) return -1;
        run.gear = run.lowest_gear = vehicle.get_current_gear() - 1;
        run.rpm = vehicle.get_current_engine_rpm();
        run.speed_loss = 0;
        const float entry = speed;
        vehicle.set_throttle(1);
        for (int i = 0; i * dt < 40; ++i)
        {
            const float previous = speed;
            speed = step(vehicle);
            run.lowest_gear = PxMin(run.lowest_gear, vehicle.get_current_gear() - 1);
            run.speed_loss = PxMax(run.speed_loss, (entry - speed) * 3.6f);
            if (preset.manual_transmission && vehicle.get_current_gear() != top) return -1;
            auto elapsed = [&](float target) { return (i + (target - previous) / (speed - previous)) * dt; };
            if (fixed_gear == 6)
            {
                if (run.at90 < 0 && speed >= 90 / 3.6f) run.at90 = elapsed(90 / 3.6f);
                if (run.at120 < 0 && speed >= 120 / 3.6f) run.at120 = elapsed(120 / 3.6f);
            }
            if (speed >= finish) return elapsed(finish);
        }
        return -1;
    }

    float skidpad(const car::car_preset& preset, float sign) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        vehicle.get_spec().assists.steering_speed_reduction = 0;
        record(vehicle, sign > 0 ? "lap_right.csv" : "lap_left.csv");
        vehicle.set_throttle(1);
        float speed = 0;
        for (int i = 0; i * dt < 30 && speed < 11; ++i) speed = step(vehicle);
        const auto* body = vehicle.get_body();
        constexpr float radius = 45.72f;
        const auto world_center = body->getGlobalPose().transform(PxVec3(sign * radius, 0, 0)) + vehicle.get_scene_origin();
        float steer = 0.15f, pedal = 0.25f, target = 11, best = -1;
        float last_angle = 0, progress = 0;
        std::deque<std::pair<float, float>> history;
        for (int i = 0; i * dt < 55; ++i)
        {
            // Position and radial speed must describe the same point. PhysX
            // reports velocity at the mass center, displaced from the origin.
            const auto actor = body->getGlobalPose();
            const auto center = world_center - vehicle.get_scene_origin();
            const auto offset = actor.p - center;
            const auto velocity = body->getLinearVelocity() - body->getAngularVelocity().cross(actor.q.rotate(body->getCMassLocalPose().p));
            const float distance = sqrtf(offset.x * offset.x + offset.z * offset.z);
            const float error = distance - radius;
            const float outward = (offset.x * velocity.x + offset.z * velocity.z) / PxMax(distance, 1.0f);
            const float yaw = body->getAngularVelocity().y * sign;
            const float angle = atan2f(offset.z, -sign * offset.x);
            const float delta = angle - last_angle;
            progress += atan2f(sinf(delta), cosf(delta));
            last_angle = angle;

            // Both axles must straddle the painted line for a whole revolution.
            // Read the solved positions, not the previous tick's cached hubs.
            const float time = i * dt;
            auto inside = [&](int index)
            {
                const auto hub = vehicle.get_multibody_state().corners[index].wheel_body;
                if (!hub) throw std::runtime_error("Missing skidpad wheel");
                const auto r = hub->getGlobalPose().p - center;
                return r.x * r.x + r.z * r.z < radius * radius;
            };
            if (inside(car::front_left) != (sign < 0) || inside(car::front_right) != (sign > 0) ||
                inside(car::rear_left) != (sign < 0) || inside(car::rear_right) != (sign > 0))
                history.clear();
            else
            {
                history.emplace_back(progress, time);
                const float start = progress - PxTwoPi;
                while (history.size() > 1 && history[1].first <= start) history.pop_front();
                if (history.size() > 1 && history[0].first <= start)
                {
                    const float fraction = (start - history[0].first) / (history[1].first - history[0].first);
                    const float lap = time - (history[0].second + fraction * dt);
                    best = PxMax(best, radius * PxSqr(PxTwoPi / lap) / 9.80665f);
                }
            }
            // Steer back toward the painted circle. Increase pace only
            // while the car tracks it, lifting when it starts to run wide.
            const float demand = speed / radius - yaw + 0.09f * outward + 0.05f * error;
            steer = PxClamp(steer + dt * demand, -0.7f, 0.7f);
            // Ease the acceleration ramp as the outside tires use the last
            // quarter of their force budget. No target g enters the controller.
            const auto& front = vehicle.get_wheel_state(sign > 0 ? car::front_left : car::front_right);
            const auto& rear = vehicle.get_wheel_state(sign > 0 ? car::rear_left : car::rear_right);
            const float reserve = PxClamp((1.0f - PxMax(front.friction_use, rear.friction_use)) * 4.0f, 0.0f, 1.0f);
            const float rate = 0.7f * reserve - 1.5f * fabsf(error) - fabsf(outward);
            target = PxClamp(target + dt * PxClamp(rate, -1.5f, 0.7f), 9.0f, 27.0f);
            pedal = PxClamp(pedal + (target - speed) * dt * 0.14f, 0.0f, 1.0f);
            vehicle.set_throttle(PxClamp(pedal + (target - speed) * 0.2f, 0.0f, 1.0f));
            vehicle.set_steering(sign * steer);
            speed = step(vehicle);
            if (fabsf(error) > 8 || speed < 6) break;
        }
        return best;
    }

    // Repeat the playground inputs at a fixed entry speed. Leave the
    // preset steering assist on so the traces include controller behavior.
    enum class steering_test { stick, direct, recovery, early };

    // How wide is the controllable region between an ordinary corner and
    // a spin? Run one steering policy at fixed exit pedal positions.
    // Only the normal driver inputs reach the car. Never apply yaw torque.
    void slide(const car::car_preset& preset, const std::string& id, std::ostream& out,
        float turn_in, float gain, bool grid, float pedal_swing) const
    {
        enum class controls { standard, no_tc, wheel };
        const auto trial = [&](bool dirt, controls mode, float turn, float pedal)
        {
            car::Simulation vehicle;
            if (dirt) vehicle.surface_resolver = [](const PxRigidActor*) { return car::surface_dirt; };
            initialize(vehicle, preset);
            vehicle.set_throttle(0.8f);
            const float entry = (dirt ? 45 : 60) / 3.6f;
            float speed = 0;
            for (int i = 0; i * dt < 30 && speed < entry; ++i) speed = step(vehicle);
            if (speed < entry) throw std::runtime_error("Unreachable corner entry for " + id);
            vehicle.set_throttle(0.12f);
            for (int i = 0; i * dt < 0.35f; ++i) speed = step(vehicle);
            const bool direct = mode == controls::wheel;
            if (mode != controls::standard) vehicle.set_tc_level(0);
            if (direct)
            {
                vehicle.set_steering_level(0);
                vehicle.set_stability_level(0);
                vehicle.set_abs_level(0);
            }
            const auto* body = vehicle.get_body();
            const float dz = PxClamp(preset.steering_deadzone, 0.0f, 0.95f);
            float peak = 0, held = 0, longest = 0, tc = 0, total = 0;
            const float swing = PxMin(pedal_swing, 1.0f - pedal);
            float min_slip = 180, max_slip = -180, pedal_error = 0;
            int samples = 0;
            float last_beta = 0, beta = 0, yaw = 0, filtered_rate = 0, command = 0;
            const auto sense = [&]()
            {
                const auto pose = body->getGlobalPose();
                const auto local = pose.q.rotateInv(body->getLinearVelocity());
                yaw = pose.q.rotateInv(body->getAngularVelocity()).y;
                beta = -atan2f(local.x, local.z);
            };
            sense();
            const int update = PxMax(1, int(roundf(0.05f / dt)));
            for (int i = 0; i * dt < 5.5f; ++i)
            {
                const float t = i * dt;
                if (i % update == 0)
                {
                    // A 20 Hz test driver unwinds as sideslip develops.
                    // Request the same road angle before the car's own aids.
                    const float rate = (beta - last_beta) / (update * dt);
                    last_beta = beta;
                    filtered_rate += 0.45f * (rate - filtered_rate);
                    const float correction = PxMax(0.0f, beta - 0.065f + 0.12f * filtered_rate);
                    const float angle = PxClamp(turn * PxMin(1.0f, t / 0.4f) - gain * correction,
                        -preset.max_steer_angle, preset.max_steer_angle);
                    const float rack = vehicle.rack_from_road_angle(angle);
                    const float axis = PxMin(powf(fabsf(rack), 1.0f / preset.steering_linearity) /
                        PxMax(vehicle.get_steering_speed_limit(), 0.01f), 1.0f);
                    command = direct ? rack : copysignf(dz + (1 - dz) * axis, rack);
                }
                vehicle.set_steering(command, direct);
                // Two small pedal cycles after the ramp. Keep an unmodulated
                // full-throttle row as a control and preserve the mean demand.
                float request = 0.12f + (pedal - 0.12f) * PxClamp((t - 0.75f) / 0.4f, 0.0f, 1.0f);
                if (swing > 0 && t >= 1.5f) request += swing * sinf(PxPi * (t - 1.5f));
                vehicle.set_throttle(request);
                speed = step(vehicle);
                sense();
                const float slip = beta * 180 / PxPi;
                if (t >= 2.5f)
                {
                    min_slip = PxMin(min_slip, slip);
                    max_slip = PxMax(max_slip, slip);
                    pedal_error += fabsf(vehicle.get_throttle() - request);
                    ++samples;
                }
                if (t >= 1.15f)
                {
                    const bool sustained = slip >= 8 && slip <= 25 && speed > 8 && yaw > 0.15f;
                    held = sustained ? held + dt : 0;
                    if (sustained) total += dt;
                    longest = PxMax(longest, held);
                    if (vehicle.is_tc_active()) tc += dt;
                }
                peak = PxMax(peak, fabsf(slip));
                if (peak > 60) break;
            }
            const char* control = direct ? "wheel" : mode == controls::no_tc ? "no_tc" : "standard";
            out << id << ',' << (dirt ? "dirt" : "asphalt") << ',' << control << ',' << pedal << ',' << peak
                << ',' << longest << ',' << total << ',' << tc << ',' << int(peak > 60) << ',' << speed * 3.6f
                << ',' << beta * 180 / PxPi << ',' << turn << ',' << gain << ',' << swing
                << ',' << (samples && peak <= 60 ? max_slip - min_slip : -1)
                << ',' << (samples && peak <= 60 ? pedal_error / samples : -1) << '\n';
        };
        if (grid)
        {
            for (float turn : {0.105f, 0.120f, 0.135f})
            for (int n = 0; n <= 8; ++n)
                trial(false, controls::standard, turn, 0.6f + n * 0.05f);
            return;
        }
        for (bool dirt : {false, true})
        for (controls mode : {controls::standard, controls::no_tc, controls::wheel})
        for (int n = 0; n <= 6; ++n)
            trial(dirt, mode, turn_in, 0.4f + n * 0.1f);
    }

    // Distinguish a tight circle from a powerslide by measuring rotation
    // while the driven tires are actually slipping.
    void rotation(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        // Keep the installed front axle in the assembly in both modes.
        // Exercise the selector at rest and reject a shift under way.
        for (int mode = 0; mode <= int(preset.part_time_4wd); ++mode)
        for (bool dirt : {false, true})
        for (int test = 0; test < 3; ++test)
        {
            const bool pull = test != 2;
            const bool power = test != 0;
            car::Simulation vehicle;
            if (dirt) vehicle.surface_resolver = [](const PxRigidActor*) { return car::surface_dirt; };
            initialize(vehicle, preset);
            if (preset.part_time_4wd && (vehicle.active_drivetrain() != 0 ||
                (mode && (!vehicle.set_four_wheel_drive(true) || vehicle.active_drivetrain() != 2))))
                throw std::runtime_error("Invalid transfer case selection for " + id);
            const float entry = (pull ? 60 : 20) / 3.6f;
            vehicle.set_throttle(1);
            float speed = 0;
            float front_drive = 0;
            for (int i = 0; i * dt < 30 && speed < entry; ++i)
            {
                speed = step(vehicle);
                front_drive = PxMax(front_drive, fabsf(vehicle.get_wheel_state(car::front_left).drive_torque));
            }
            if (preset.part_time_4wd && (front_drive > 1.0f) != (mode != 0))
                throw std::runtime_error("Front drive torque disagrees with transfer case for " + id);
            if (speed < entry) throw std::runtime_error("Rotation test failed to reach entry speed for " + id);
            if (preset.part_time_4wd && vehicle.set_four_wheel_drive(!mode))
                throw std::runtime_error("Transfer case shifted at speed for " + id);
            if (preset.rear_spool)
            {
                const float left = vehicle.get_wheel_angular_velocity(car::rear_left);
                const float right = vehicle.get_wheel_angular_velocity(car::rear_right);
                if (!(left > 0 && right > 0 && fabsf(left - right) < 0.05f * (left + right)))
                    throw std::runtime_error("Rear spool failed to co-rotate for " + id);
            }
            const auto* body = vehicle.get_body();
            auto forward = body->getGlobalPose().q.getBasisVector2();
            float rear_difference = 0, rear_rotation = 0;
            float heading = 0, at_release = 0, peak = 0, sliding = 0, rear_lock = 0, front_lock = 0, roll = 0;
            for (int i = 0; i * dt < (power ? 8 : 3); ++i)
            {
                const float t = i * dt;
                const bool lever = pull && t >= 0.4f && t < 1.4f;
                vehicle.set_steering(1);
                vehicle.set_handbrake(lever ? 1.0f : 0.0f);
                vehicle.set_throttle(power && (!pull || t >= 1.4f) ? 1.0f : 0.0f);
                speed = step(vehicle);
                if (lever && vehicle.get_assist_state().stability_active)
                    throw std::runtime_error("Stability control opposed handbraking for " + id);
                const auto q = body->getGlobalPose().q;
                const auto next = q.getBasisVector2();
                heading += atan2f(forward.z * next.x - forward.x * next.z, forward.x * next.x + forward.z * next.z);
                forward = next;
                const auto velocity = q.rotateInv(body->getLinearVelocity());
                const float beta = atan2f(fabsf(velocity.x), velocity.z);
                if (speed > 2) peak = PxMax(peak, beta);
                roll = PxMax(roll, fabsf(atan2f(q.getBasisVector0().y, q.getBasisVector1().y)));
                const auto& rl = vehicle.get_wheel_state(2);
                const auto& rr = vehicle.get_wheel_state(3);
                if (power && t >= 1.4f)
                {
                    rear_difference += fabsf(rl.angular_velocity - rr.angular_velocity) * dt;
                    rear_rotation += (fabsf(rl.angular_velocity) + fabsf(rr.angular_velocity)) * 0.5f * dt;
                }
                if (lever)
                {
                    at_release = heading;
                    for (int w = 0; w < 4; ++w)
                    {
                        const auto& wheel = vehicle.get_wheel_state(w);
                        if (wheel.grounded && fabsf(wheel.angular_velocity * wheel.effective_radius) < 0.05f * speed)
                            (w < 2 ? front_lock : rear_lock) += 0.5f * dt;
                    }
                }
                if (power && t >= 1.4f && speed > 2 && beta > PxPi / 9 && rl.grounded && rr.grounded &&
                    rl.wheel_speed_slip > 0.2f && rr.wheel_speed_slip > 0.2f)
                    sliding += dt;
            }
            if (power && preset.rear_spool && (rear_rotation < 1.0f || rear_difference > 0.03f * rear_rotation))
                throw std::runtime_error("Rear spool lost synchronisation under power for " + id);
            constexpr float degrees = 180.0f / PxPi;
            out << id << ',' << (dirt ? "dirt" : "asphalt") << ',' << (pull ? power ? "pull_power" : "pull" : "power")
                << ',' << front_lock << ',' << rear_lock << ',' << at_release * degrees << ',' << heading * degrees
                << ',' << peak * degrees << ',' << sliding << ',' << roll * degrees << ',' << speed * 3.6f
                << ',' << vehicle.active_drivetrain() << ',' << vehicle.get_abs_level() << ',' << vehicle.get_tc_level()
                << ',' << vehicle.get_stability_level() << ',' << vehicle.get_steering_level() << '\n';
        }
    }

    void handbrake_turn(const car::car_preset& preset, float hold, const char* name, std::ostream& out,
        steering_test steering = steering_test::stick) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        record(vehicle, name);
        vehicle.set_throttle(1);
        float speed = 0;
        for (int i = 0; i * dt < 35 && speed < 80 / 3.6f; ++i) speed = step(vehicle);
        if (speed < 78 / 3.6f)
        {
            out << ",-1,-1,-1,-1,-1,-1";
            return;
        }
        bool backwards = false;
        // NHTSA's largest 750 ms moving-average handwheel rate.
        const float wheel_step = 1189.0f * dt / car::Simulation::handwheel_lock_degrees;
        float requested = 0;
        auto turn_wheel = [&](float target)
        {
            requested += PxClamp(target - requested, -wheel_step, wheel_step);
            vehicle.set_steering(requested, true);
        };
        float peak = 0, opposite = 0, final_slip = 0, final_yaw = 0;
        for (int i = 0; i * dt < 5; ++i)
        {
            const float t = i * dt - 0.6f;
            vehicle.set_throttle(t < 0 ? 0.21f : t < hold ? 0.0f : 0.17f);
            vehicle.set_handbrake(t >= 0 && t < hold ? 1.0f : 0.0f);
            const float stick = t < hold ? 0.62f : t < hold + 0.53f ? -0.5f : 0.0f;
            // Keep the same turn-in. From the pull onwards send the nominal
            // rack request through the wheel input path, without yaw feedback.
            if ((steering == steering_test::recovery && t >= hold) ||
                (steering == steering_test::early && t >= 0.5f * hold))
            {
                // Compare identical wheel feedback starting halfway through
                // the pull and at release, with the same driver rate limit.
                const auto* body = vehicle.get_body();
                const auto q = body->getGlobalPose().q;
                const auto v = q.rotateInv(body->getLinearVelocity());
                const float limit = preset.max_steer_angle;
                const float yaw = q.rotateInv(body->getAngularVelocity()).y;
                const float angle = PxClamp(atan2f(v.x, v.z) - 0.08f * yaw, -limit, limit);
                turn_wheel(speed > 1 && !backwards ? vehicle.rack_from_road_angle(angle) : 0.0f);
            }
            else if (steering != steering_test::stick && t >= 0)
            {
                const float deadzone = PxClamp(preset.steering_deadzone, 0.0f, 0.95f);
                const float axis = PxMax(fabsf(stick) - deadzone, 0.0f) / (1.0f - deadzone);
                turn_wheel(copysignf(powf(axis * vehicle.get_steering_speed_limit(), preset.steering_linearity), stick));
            }
            else vehicle.set_steering(stick);
            speed = step(vehicle);
            const float input = vehicle.get_steering();
            const float command = copysignf(powf(fabsf(input), preset.steering_linearity), input);
            if (t < 0)
            {
                requested = command;
                continue;
            }
            if (steering != steering_test::stick && !(fabsf(command - requested) < 1e-4f))
                throw std::runtime_error("Direct handwheel command was filtered or assisted");
            const auto* body = vehicle.get_body();
            const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
            // Positive steer produces negative body slip. Keep the return
            // swing separate. A stationary car has no useful slip angle.
            const float beta = speed > 1.0f ? atan2f(local.x, local.z) * 180 / PxPi : 0.0f;
            if (!backwards) peak = PxMax(peak, -beta);
            // Crossing +/-180 degrees while rolling backwards is not a
            // second swing. Retain the pre-spin peaks and report the crossing.
            if (t >= hold && !backwards) opposite = PxMax(opposite, beta);
            backwards |= speed > 1.0f && local.z <= 0;
            // A single zero crossing can hide an ongoing oscillation.
            if (t >= 3.9f)
            {
                final_slip = PxMax(final_slip, fabsf(beta));
                final_yaw = PxMax(final_yaw, fabsf(body->getAngularVelocity().y));
            }
        }
        out << ',' << peak << ',' << opposite << ',' << final_slip << ',' << final_yaw << ',' << speed * 3.6f << ',' << int(backwards);
    }

    // Exercise the runtime adjustments after the final measurement of this car.
    static void check_axle_pressures(car::Simulation& vehicle)
    {
        vehicle.get_spec().tire_pressure_reference_temp = 20;
        vehicle.ambient_pressure = 85000;
        for (int i = 0; i < car::wheel_count; ++i)
        {
            auto& tire = vehicle.get_wheel_state(i);
            tire.thermal.reset_temperature(70);
            tire.damage = 0;
        }
        const auto check = [&](float front, float rear)
        {
            for (int i = 0; i < car::wheel_count; ++i)
            {
                const float cold = i < car::rear_left ? front : rear;
                const float hot = (cold + 1.01325f) * 343.15f / 293.15f - 0.85f;
                if (!(fabsf(vehicle.get_wheel_state(i).pressure_bar - hot) < 1e-5f))
                    throw std::runtime_error("Axle inflation pressure mismatch");
            }
        };
        vehicle.set_axle_tire_pressures(2.2f, 2.0f);
        check(2.2f, 2.0f);
        vehicle.set_tire_pressure(2.3f);
        check(2.3f, 2.3f);
    }

    static void check_engine_map(const car::car_preset& preset)
    {
        // Independent monotone Hermite values on a nonuniform map with
        // a flat shelf and a steep limiter. Includes both end intervals.
        constexpr float x[] = {1000, 2000, 4000, 4500, 6500, 6800};
        constexpr float y[] = {100, 180, 240, 240, 195, 0};
        constexpr float midpoint[] = {146.33865f, 221.48936f, 240, 231.61956f, 122.82636f};
        for (int i = 0; i < 5; ++i)
        {
            const float sample = car::sample_engine_map(x, y, 6, (x[i] + x[i + 1]) / 2);
            if (!(fabsf(sample - midpoint[i]) < 0.001f))
                throw std::runtime_error("Torque interpolation changed");
        }
        // Warm motored friction, 82 mm stroke, from figure 4 of SAE
        // 2016-01-2160. Values read approximately from the measured points.
        car::car_preset bench;
        bench.engine_displacement_l = 1;
        bench.engine_idle_rpm = 800;
        bench.engine_stroke_mm = 82;
        bench.engine_friction = 0.022f;
        bench.engine_torque_is_net = true;
        constexpr float measured_bar[] = {0.75f, 0.85f, 0.92f, 1.00f};
        for (int i = 0; i < 4; ++i)
        {
            const float omega = (1500 + 500 * i) * PxTwoPi / 60;
            const float bar = car::mechanical_loss(bench, omega) * 4 * PxPi / 100;
            if (!(fabsf(bar - measured_bar[i]) < 0.03f)) throw std::runtime_error("Warm friction pressure");
        }
        const float omega = 3000 * PxTwoPi / 60;
        const float pump = car::pumping_torque(bench, omega, 100000);
        if (!(fabsf(pump * 4 * PxPi - 75.0f) < 0.001f && car::pumping_torque(bench, omega, 80000) < pump))
            throw std::runtime_error("Four-stroke pumping work");
        // One atmosphere gauge doubles absolute pressure. Perfect cooling
        // doubles air mass, isentropic compression alone gives 2^(1/gamma).
        car::car_preset compressor;
        compressor.compressor_efficiency = 1;
        if (fabsf(car::charge_density_ratio(compressor, 1.01325f) - 1.6406707f) > 1e-5f)
            throw std::runtime_error("Adiabatic compressor density");
        compressor.intercooler_effectiveness = 1;
        if (car::charge_density_ratio(compressor, 1.01325f) != 2 || car::charge_density_ratio(compressor, 0) != 1)
            throw std::runtime_error("Intercooler density limits");
        if (preset.engine_map_count < 2) return;
        float peak = 1, power = 0;
        for (int i = 0; i < preset.engine_map_count; ++i)
        {
            peak = PxMax(peak, preset.engine_map_torque[i]);
            power = PxMax(power, preset.engine_map_rpm[i] * preset.engine_map_torque[i]);
        }
        const float scale = preset.engine_peak_torque / peak;
        for (int i = 1; i < preset.engine_map_count; ++i)
        {
            const float a = preset.engine_map_torque[i - 1] * scale, b = preset.engine_map_torque[i] * scale;
            for (int j = 0; j <= 32; ++j)
            {
                const float rpm = preset.engine_map_rpm[i - 1] + (preset.engine_map_rpm[i] - preset.engine_map_rpm[i - 1]) * j / 32;
                const float t = car::engine_torque_curve(preset, rpm);
                if (!(t >= PxMin(a, b) - 0.001f && t <= PxMax(a, b) + 0.001f && t * rpm <= power * scale * 1.00001f &&
                    (j != 0 || fabsf(t - a) < 0.001f) && (j != 32 || fabsf(t - b) < 0.001f)))
                    throw std::runtime_error("Engine curve violates a map point or power limit");
            }
        }
    }

    static void check_contact_geometry()
    {
        // Recover the drum test damping from the measured stiffness,
        // including direction symmetry and the high-speed boundary.
        auto check_loss = [](float speed, float angle, float stiffness, float expected)
        {
            const float damping = stiffness * car::tire_vertical_loss_time(speed / 3.6f, angle * PxPi / 180);
            if (!(fabsf(damping - expected) < 0.001f))
                throw std::runtime_error("Tire vertical damping differs from drum calibration");
        };
        check_loss(0, 0, 231500, 163);
        check_loss(30, 0, 207000, 109);
        check_loss(45, 0, 211200, 53);
        check_loss(-30, -2, 200300, 147);
        check_loss(45, 2, 207000, 165);
        check_loss(100, 10, 207000, 165);
        // Tilt about the forward axis moves the bottom of the wheel sideways.
        // Reconstruct the rigid-body point velocity by restoring spin once.
        for (float bank : {-0.25f, 0.0f, 0.25f})
        {
            const PxQuat road(bank, PxVec3(0, 0, 1));
            const PxVec3 axis = road.rotate(PxVec3(1, 0, 0));
            const PxVec3 arm = road.rotate(PxVec3(0.04f, -0.3f, 0));
            const PxVec3 velocity(0, 0, 30);
            const PxVec3 tilt(0, 0, 2);
            const PxVec3 carrier = velocity + tilt.cross(arm);
            for (float spin : {-100.0f, 0.0f, 100.0f})
            {
                const PxVec3 angular = axis * spin + tilt;
                const auto actual = car::tire_carrier_velocity(velocity, angular, axis, arm);
                const auto patch = actual + (axis * spin).cross(arm);
                if (!((actual - carrier).magnitude() < 1e-5f &&
                      (patch - velocity - angular.cross(arm)).magnitude() < 1e-5f))
                    throw std::runtime_error("Tread velocity lost tilt or double-counted wheel spin");
            }
        }

        const PxVec3 center(2, 1, -4);
        constexpr float radius = 0.33f, compression = 0.016f;
        for (float bank : {-0.25f, 0.0f, 0.25f})
        for (float camber : {-0.12f, 0.0f, 0.12f})
        {
            const PxQuat road(bank, PxVec3(0, 0, 1));
            const PxVec3 normal = road.rotate(PxVec3(0, 1, 0));
            const PxVec3 axis = road.rotate(PxVec3(cosf(camber), sinf(camber), 0));
            const float height = radius * cosf(camber) - compression;
            PxVec3 point;
            const float depth = car::planar_tread_contact(center, axis, normal, radius, height, point);
            const PxVec3 arm = point - center;
            if (!(fabsf(depth - compression) < 1e-6f && fabsf(arm.dot(normal) + height) < 1e-6f &&
                  fabsf(arm.dot(axis)) < 1e-6f && fabsf(arm.cross(normal).dot(axis)) < 1e-6f))
                throw std::runtime_error("Planar tire reaction outside tread plane or generating axle torque");
        }
    }

    static void check_brush_relaxation(car::Simulation& vehicle)
    {
        car::brush_tire_params brush;
        brush.patch_half_length = 0.07f;
        brush.carcass_length = 0.54f;
        const auto linear = car::brush_relaxation(brush, 0.61f, 0, 0);
        const auto lock = car::brush_relaxation(brush, 0.61f, 1, 1);
        const auto sideways = car::brush_relaxation(brush, 0.61f, 1, 0);
        const auto diagonal = car::brush_relaxation(brush, 0.61f, 1, 0.5f);
        if (!(fabsf(linear.longitudinal - 0.61f) < 1e-6f && fabsf(linear.lateral - 0.61f) < 1e-6f &&
            lock.longitudinal == brush.patch_half_length && sideways.lateral == brush.patch_half_length &&
            fabsf(lock.lateral - 0.25f) < 1e-6f && fabsf(sideways.longitudinal - lock.lateral) < 1e-6f &&
            fabsf(diagonal.longitudinal - 0.16f) < 1e-6f && fabsf(diagonal.lateral - 0.16f) < 1e-6f))
            throw std::runtime_error("Brush tangent or radial response changed");

        // Adding rolling delay does not change the force Jacobian. Only
        // the load still in adhesion contributes to this extra delay.
        for (float x : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f})
        {
            const auto base = car::brush_relaxation(brush, 0.61f, x, 0.5f);
            const auto damped = car::brush_relaxation(brush, 0.61f, x, 0.5f, 1, 1, 0.3f);
            const float sliding = x * x * (3 - 2 * x);
            if (!(fabsf(damped.lateral - base.lateral - 0.3f * (1 - sliding)) < 1e-6f &&
                  base.longitudinal == damped.longitudinal && base.xy == damped.xy && base.yx == damped.yx))
                throw std::runtime_error("Brush response lost adhesion weighting");
        }

        // In normalized slip space the same perturbation must relax at the
        // same rate after rotating or reflecting the entire maneuver.
        for (float angle : {-1.20f, -0.785398f, 0.3f, 0.785398f, 1.20f})
        for (float scale : {0.5f, 1.0f, 2.0f})
        for (bool tangent : {false, true})
        {
            const float nx = cosf(angle), ny = sinf(angle);
            const auto lengths = car::brush_relaxation(brush, 0.61f, 1, nx * nx, nx * ny, scale);
            const float dx = tangent ? -ny : nx;
            const float dy = (tangent ? nx : ny) / scale;
            const float distance = tangent ? 0.25f : 0.07f;
            float x = 0, y = 0;
            lengths.advance(distance, dx, dy, x, y);
            const float gain = 1.0f - expf(-1.0f);
            if (!(fabsf(x - dx * gain) < 1e-5f && fabsf(y - dy * gain) < 1e-5f))
                throw std::runtime_error("Combined-slip relaxation depends on wheel-axis orientation");
        }

        // Increasing slip along a fixed direction cannot rotate the
        // force of an isotropic brush. Exercise both ways of rolling,
        // both sides of the car, traction and braking.
        auto tire = vehicle.get_spec();
        tire.camber_thrust_coeff = tire.tire_cross_scrub_loss = 0;
        tire.tire_slide_friction_ratio = 1;
        car::brush_tire_params patch;
        patch.stiffness_long = patch.stiffness_lat = 60000;
        patch.patch_half_length = 0.08f;
        patch.carcass_length = 0.5f;
        patch.lateral_length = patch.carcass_length + patch.patch_half_length;
        for (float direction : {-1.0f, 1.0f})
        for (float side : {-1.0f, 1.0f})
        for (float sign : {-1.0f, 1.0f})
        {
            car::wheel w{};
            w.peak_force_long = w.peak_force_lat = 4000;
            const auto angle = [=](float k) { return side * atanf(k / (1.0f - PxMax(sign * k, 0.0f))); };
            w.slip_ratio = direction * sign * 0.2f;
            w.slip_angle = angle(0.2f);
            float saturation = 0;
            const auto check_force = [&]()
            {
                const auto force = car::evaluate_brush_model(tire, patch, w.slip_ratio, w.slip_angle, 0,
                    4000, 4000, 4000, 1, saturation, direction);
                w.longitudinal_fraction = force.longitudinal_fraction;
                const float heading = atan2f(-side * force.lateral, direction * sign * force.longitudinal);
                if (!(fabsf(heading - PxPi * 0.25f) < 1e-5f))
                    throw std::runtime_error("Radial slip step rotated the tire force");
            };
            check_force();
            for (int step = 0; step < 8; ++step)
            {
                const float k = step < 4 ? 0.3f : 0.2f;
                const float road = 20 * (1 - PxMax(sign * k, 0.0f));
                const float tread = 20 * (1 + PxMin(sign * k, 0.0f));
                vehicle.relax_tire_slip(w, direction * sign * k, angle(k), road / cosf(angle(k)),
                    direction * tread, 0.004f, direction * road, patch, saturation);
                check_force();
            }
        }

        // At full lateral saturation the relaxation length is the half
        // patch. A spinning tire must shed stale lateral slip even with
        // zero hub speed. One patch length reduces it by a factor of e.
        for (float tread : {-20.0f, 20.0f})
        {
            car::wheel wheel{};
            wheel.slip_angle = 0.3f;
            wheel.longitudinal_fraction = 0;
            vehicle.relax_tire_slip(wheel, copysignf(1, tread), 0, 0, tread,
                brush.patch_half_length / fabsf(tread), 0, brush, 1);
            // As the tread accelerates the angle alone no longer measures
            // lateral slip. Recover its component in the shared coordinates.
            const float lateral = tanf(wheel.slip_angle) * (1.0f - fabsf(wheel.slip_ratio));
            if (!(fabsf(lateral - tanf(0.3f) * expf(-1.0f)) < 1e-5f))
                throw std::runtime_error("Spinning tread retained stale lateral deformation");
        }
    }

    static void check_rolling_radius()
    {
        constexpr float base = 0.01f;
        const float rolling = car::rolling_coefficient(base, 20, 1);
        if (car::rolling_coefficient(0, 20, 1) != 0 || car::rolling_coefficient(base, 0, 1) != base ||
            rolling != car::rolling_coefficient(base, -20, 1) || !(rolling > base) ||
            !(car::rolling_coefficient(base, 20, 0.8f) > rolling && car::rolling_coefficient(base, 20, 1.2f) < rolling) ||
            !(car::rolling_coefficient(base, 50, 1) > car::rolling_coefficient(base, 32, 1)) ||
            car::rolling_coefficient(base, 60, 1) != car::rolling_coefficient(base, 100, 1))
            throw std::runtime_error("Invalid rolling resistance response to speed or inflation");

        // Michelin's worked gauge-pressure example, then a separate
        // 195/70 R14 at 5360 N (op het Veld, Table D.1, see road_load.md).
        const float low = car::rolling_coefficient(base, 20, 1.1f / 2.1f);
        if (!(fabsf(low / rolling - 1.295f) < 0.001f) || car::rolling_coefficient(base, 20, 0) != low ||
            car::rolling_coefficient(base, 20, 2) != car::rolling_coefficient(base, 20, 1.5f))
            throw std::runtime_error("Invalid rolling resistance pressure range");
        constexpr float pressure_pairs[][3] = {{5.6f, 41, 35}, {9.7f, 43, 37}, {15.3f, 46, 39}, {30.6f, 59, 48}};
        float squared_error = 0.0f;
        for (const auto& [speed_mps, force_2_bar, force_3_bar] : pressure_pairs)
        {
            const float ratio = car::rolling_coefficient(base, speed_mps, 2.0f / 2.3f) /
                                car::rolling_coefficient(base, speed_mps, 3.0f / 2.3f);
            const float error = ratio - force_2_bar / force_3_bar;
            squared_error += error * error;
        }
        if (!(sqrtf(squared_error / std::size(pressure_pairs)) < 0.03f))
            throw std::runtime_error("Rolling resistance ratio outside the measured pressure band");

        // Approximate free-rolling radii in mm digitized from Fig. 6.1.
        // The shared coefficients include this tire in their fit.
        constexpr float measured[2][3] = {{312.4f, 310.8f, 310.0f}, {311.5f, 310.1f, 309.5f}};
        for (int row = 0; row < 2; ++row)
        {
            const float stiffness = car::tire_radial_stiffness(213000, row == 0 ? 2.5f : 2.0f, 2.5f, 0.35f);
            float previous = 0.3173f;
            for (int j = 0; j < 3; ++j)
            {
                const float radius = car::tire_rolling_radius(0.3173f, 1850.0f * (j + 1), 3700, stiffness, 213000);
                if (!(radius < previous && fabsf(1000 * radius - measured[row][j]) < 0.6f))
                    throw std::runtime_error("Rolling radius outside the flat-plank measurement band");
                previous = radius;
            }
        }
        if (car::tire_rolling_radius(0.3f, 0, 3700, 213000, 213000) != 0.3f ||
            car::tire_rolling_radius(0.3f, 50000, 3700, 12000, 213000) < 0.25f)
            throw std::runtime_error("Invalid rolling radius at zero load or rim support");
    }

    static void check_differential()
    {
        using car::differential_transfer;
        for (float dt : {0.01f, 0.005f, 0.0025f, spartan::physics_step::seconds})
        {
            const float a = dt / 1.5f, b = dt / 2.0f;
            // At 2 rad/s of slip, 120 Nm of clutch friction plus 60 Nm/(rad/s)
            // of drag exactly balance opposing 240 Nm external loads.
            const float left = 52 + 240 * a, right = 50 - 240 * b;
            const float forward = differential_transfer(left, right, a, b, 0, 0, 120, 60);
            const float swapped = differential_transfer(right, left, b, a, 0, 0, 120, 60);
            if (fabsf(forward - 240) > 0.002f || swapped != -forward ||
                differential_transfer(left, right, a, b, 0, 0, 0, 0) != 0)
                throw std::runtime_error("Differential steady slip or symmetry failed");

            // A held right wheel absorbs 50 Nm without turning. A stronger
            // left drive breaks the clutch loose before overcoming the brake.
            for (float sign : {-1.0f, 1.0f})
            {
                const float held = differential_transfer(sign * 50 * a, 0, a, b, 0, 200, 120, 60);
                const float sliding = differential_transfer(sign * 300 * a, 0, a, b, 0, 200, 120, 0);
                if (fabsf(held - sign * 50) > 0.002f || fabsf(sliding - sign * 120) > 0.002f ||
                    differential_transfer(sign * a, 0, a, b, 2, 2, 120, 60) != 0)
                    throw std::runtime_error("Differential and caliper hold disagree");
            }
            // Removing 1 rad/s of slip in 1 ms requires about 857 Nm with these inertias.
            const float stick = differential_transfer(1, 0, a, b, 0, 0, 1000, 0);
            const float drag = differential_transfer(1, 0, a, b, 0, 0, 0, 60);
            if (fabsf(1 - stick * (a + b)) > 1e-5f || fabsf(drag - 60 * (1 - drag * (a + b))) > 1e-4f)
                throw std::runtime_error("Differential locking or viscous response failed");
        }
    }

    static void check_shaft()
    {
        // 100 Nms rotating about +Z at 0.5 rad/s yaw needs 50 Nm
        // about +X. The opposite torque on the mounts does no yaw work.
        const PxVec3 spin(0, 0, 1), yaw(0, 0.5f, 0);
        const PxVec3 reaction = car::rotor_reaction(spin, yaw, 12, 100);
        if ((reaction - PxVec3(-50, 0, -12)).magnitude() > 1e-5f ||
            car::rotor_reaction(spin, spin, 0, 100).magnitude() > 1e-5f)
            throw std::runtime_error("Incorrect engine mount reaction");
        // 4 kN on 1000 kg, radius 0.30 m. 1260 Nm at the wheels, plus
        // 36 Nm to accelerate the crank and input shaft through 10:1.
        if (fabsf(car::traction_crank_torque(1200, 4.5f, 4 / 0.3f, 0.27f, 10, 0.9f) - 176) > 0.001f)
            throw std::runtime_error("Incorrect locked driveline traction budget");
        constexpr float ie = 0.2f, ig = 0.05f, efficiency = 0.9f;
        // Signed work across the cone and gear mesh, including reverse.
        // The shaft solver holds the wheel boundary speed for one substep.
        for (float ratio : {-8.0f, 8.0f})
        for (float input : {200.0f, 400.0f, 600.0f})
        for (float capacity : {25.0f, 200.0f})
        {
            const float wheel = 400 / ratio;
            const auto sync = car::solve_synchronizer(input, wheel, ig, ratio, efficiency, capacity, 0.1f, 0.01f, 0);
            const float change = sync.input_speed - input;
            const float work = 0.5f * ig * change * (sync.input_speed + input) + sync.axle_torque * wheel * 0.01f;
            if (fabsf(work + sync.loss) > 0.001f || sync.loss < 0 || fabsf(ig * change) > capacity * 0.01f ||
                sync.axle_torque * wheel * (input - 400) < 0 || fabsf(change - PxClamp((400 - input) * 0.1f,
                    -capacity * 0.01f / ig, capacity * 0.01f / ig)) > 0.001f)
                throw std::runtime_error("Synchronizer violates torque limit or energy balance");
        }
        // An unloaded differential must reach common speed without
        // reversing slip, even when reflected wheel inertia is very small.
        for (float ratio : {-14.0f, 14.0f})
        for (float wheel : {-1.0f, 0.0f, 1.0f})
        {
            constexpr float frame = 0.01f, input = 5, inverse = 0.5f;
            const auto sync = car::solve_synchronizer(input, wheel, ig, ratio, efficiency, 100, 0, frame, inverse);
            const float end = wheel + frame * sync.axle_torque * inverse;
            const float work = 0.5f * ig * (PxSqr(sync.input_speed) - PxSqr(input)) +
                0.5f * (end * end - wheel * wheel) / inverse;
            if (fabsf(end * ratio - sync.input_speed) > 0.0001f || sync.loss < 0 || fabsf(work + sync.loss) > 0.0001f)
                throw std::runtime_error("Free wheel synchronization overshoot or energy error");
        }
        // Powered downshift with the output disconnected. A 100 Nm
        // input accelerates both rotors without borrowing wheel torque.
        constexpr float dt = spartan::physics_step::seconds;
        const auto free = car::solve_shaft(200, 200 + 100 * dt / ie, 200, 70, 0, ie, ig, 10, efficiency, 0, 0, 500, dt);
        if (!(free.torque == 0 && free.gearbox_loss == 0 && free.clutch_heat == 0 &&
            free.engine_speed == free.input_speed && fabsf(free.engine_speed - (200 + 100 * dt / (ie + ig))) < 0.0001f))
            throw std::runtime_error("Disconnected downshift violates rotor momentum");
        for (float ratio : {-10.0f, 5.0f})
        for (float load : {-1.0f, 1.0f})
        {
            const float wheel = 200 / ratio;
            const float twist = load * ratio * 0.01f;
            const auto locked = car::solve_shaft(200, 200, 200, wheel, twist, ie, ig, ratio, efficiency, 10000, 50, 500, dt);
            const float reaction = locked.torque / ratio * (load > 0 ? 1 / efficiency : efficiency);
            const float residual = (ie + ig) * (locked.engine_speed - 200) + dt * reaction;
            if (!(locked.engine_speed == locked.input_speed && locked.clutch_heat == 0 &&
                locked.gearbox_loss > 0 && fabsf(residual) < 1e-5f && load * reaction > 0))
                throw std::runtime_error("Loaded clutch lock or gearbox momentum failed");

            // Two freely rotating sides coupled through the shaft. With the
            // plates locked, backward Euler dissipates the squared increments
            // in addition to the modeled gear and damper work.
            constexpr float mobility = 0.5f, k = 10000, c = 50;
            const auto moving = car::solve_shaft(200, 200, 200, wheel, twist, ie, ig, ratio, efficiency, k, c, 500, dt, mobility);
            const float end = wheel + dt * mobility * moving.torque;
            const float rate = moving.input_speed / ratio - end;
            const float de = moving.engine_speed - 200;
            const float dw = end - wheel;
            const float da = moving.twist - twist;
            const float work = 0.5f * ((ie + ig) * de * (moving.engine_speed + 200)
                + dw * (end + wheel) / mobility + k * da * (moving.twist + twist));
            const float numerical = 0.5f * ((ie + ig) * de * de + dw * dw / mobility + k * da * da);
            if (!(moving.engine_speed == moving.input_speed && moving.clutch_heat == 0 &&
                fabsf(moving.torque - k * moving.twist - c * rate) < 0.001f &&
                fabsf(da - dt * rate) < 1e-6f && moving.gearbox_loss >= 0 &&
                fabsf(work + numerical + moving.gearbox_loss) < 0.002f))
                throw std::runtime_error("Shaft and free wheel impulse or energy mismatch");

            const float initial = 200 + load * 50;
            const auto slip = car::solve_shaft(initial, initial, 200, wheel, 0, ie, ig, ratio, efficiency, 10000, 50, 20, dt);
            const float impulse = ie * (initial - slip.engine_speed);
            if (!(fabsf(impulse - load * 20 * dt) < 1e-5f && slip.clutch_heat > 0 && slip.gearbox_loss >= 0))
                throw std::runtime_error("Sliding clutch must respect torque capacity and dissipate work");
            const auto open = car::solve_shaft(initial, initial, 200, wheel, twist, ie, ig, ratio, efficiency, 10000, 50, 0, dt);
            if (!(open.engine_speed == initial && open.clutch_heat == 0 && open.input_speed != 200))
                throw std::runtime_error("Open clutch coupled the engine or lost shaft preload");
        }
    }

    // Sensors 22 (2022), 6380, section 2.2 and Figs. 14-15. Approximate
    // mean of tread sensors 3-7 and measured lateral force coefficient.
    // Impose the measured work so tire-force errors cannot hide heat errors.
    void tread_response() const
    {
        struct sample { float seconds, mu, mean_c; };
        constexpr sample data[] = {
            {0, 0.72f, 49.2f}, {10, 0.88f, 57.8f}, {30, 0.99f, 65.2f}, {50, 1.05f, 72.4f},
            {100, 1.06f, 82.2f}, {150, 1.05f, 86.6f}, {180, 1.04f, 87.4f}
        };
        constexpr float radius = 0.1905f + 0.205f * 0.65f;
        constexpr float width = 0.205f, speed = 60 / 3.6f, load = 4000;
        constexpr float step = spartan::physics_step::seconds, ambient = 20, rolling = 0.013f;
        constexpr float shares[] = {1 / 3.0f, 1 / 3.0f, 1 / 3.0f};
        const float slip_speed = speed * sinf(8 * PxPi / 180);
        const float omega = speed * cosf(8 * PxPi / 180) / radius;
        const float area = width * 0.0029f * powf(load, 0.49f);
        car::car_preset reference{};
        reference.tire_min_temp = 0;
        reference.tire_max_temp = 350;
        const float capacity = car::tread_heat_capacity(reference, radius, width);
        car::tire_thermal tire;
        tire.reset_temperature(40);
        for (float& t : tire.belt) t = 45;
        for (float& t : tire.surface) t = data[0].mean_c;

        std::ofstream csv(traces / "tread_response.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "seconds,measured_mu,measured_mean_c,simulated_mean_c,bulk_c,core_c\n";
        int tick = 0;
        sample previous = data[0];
        for (const sample& point : data)
        {
            const int end = static_cast<int>(point.seconds / step + 0.5f);
            const int start = tick;
            for (; tick < end; ++tick)
            {
                const float mu = previous.mu + (point.mu - previous.mu) * (tick - start + 0.5f) / (end - start);
                const float rotation = (tick + 0.5f) * step * omega;
                const car::tire_thermal::footprint patch(rotation);
                float watts[car::tire_thermal::sectors] = {};
                watts[patch.first] = load * mu * slip_speed * (1 - patch.fraction);
                watts[patch.second] = load * mu * slip_speed * patch.fraction;
                car::integrate_tire_thermal(tire, reference, capacity, shares, rotation, watts,
                    rolling * load * speed, speed, step, ambient, ambient, area);
            }
            csv << point.seconds << ',' << point.mu << ',' << point.mean_c << ',' << tire.avg_surface()
                << ',' << tire.belt[0] << ',' << tire.core << '\n';
            previous = point;
        }
    }

    static void check_brake_heat(const car::car_preset& preset)
    {
        auto disc = preset;
        disc.brake_cooling_base = 8;
        disc.brake_cooling_airflow = 1;
        disc.brake_thermal_mass = 5;
        disc.brake_specific_heat = 500;
        disc.brake_emissivity = 0;
        auto cool = [&](float t, float speed, float radius)
        {
            return car::brake_temperature_after_cooling(disc, radius, t, 20, speed, 1);
        };
        const float linear = cool(600, 0, 0.15f);
        if (fabsf(linear - (20 + 580 * expf(-8.0f / 2500))) > 0.001f || cool(20, 10, 0.15f) != 20 ||
            cool(0, 10, 0.15f) <= 0 || cool(600, 10, 0.15f) >= linear)
            throw std::runtime_error("Brake cooling boundary or heat capacity mismatch");
        disc.brake_emissivity = 0.55f;
        const float hot = cool(600, 0, 0.15f);
        if (!(hot < linear && cool(600, 0, 0.2f) < hot && hot > 20))
            throw std::runtime_error("Brake radiation must scale with disc area");
    }

    static void check_tread_wear(const car::car_preset& preset)
    {
        auto spec = preset;
        spec.load_reference = 4000;
        spec.tire_wear_rate = 0.001f;
        spec.tire_wear_heat_mult = 0;
        constexpr int n = car::tire_thermal::sectors;
        const float shares[] = {0.2f, 0.3f, 0.5f};
        float uniform[n], locked[n] = {40000};
        for (float& power : uniform) power = locked[0] / n;
        car::wheel a{}, b{};
        for (float spin : {-1.2f, 1.2f})
        {
            const PxQuat pose(spin, PxVec3(1, 0, 0));
            a.grounded = true;
            a.contact_normal = PxQuat(0.2f, PxVec3(1, 0, 0)).rotate(PxVec3(0, 1, 0));
            if (fabsf(a.contact_phase(pose, PxVec3(0, -1, 0)) - (spin - 0.2f)) > 1e-6f)
                throw std::runtime_error("Tread phase diverged from wheel orientation");
        }
        // 4 kJ at 4 kN is one metre of equivalent slip. Redistributing
        // the work changes the local depth but preserves total loss.
        car::integrate_tread_wear(a, spec, shares, uniform, 0.1f);
        for (int i = 0; i < 10; ++i) car::integrate_tread_wear(b, spec, shares, locked, 0.01f);
        if (!(fabsf(a.wear - 0.001f) < 1e-7f && fabsf(b.wear - a.wear) < 1e-7f &&
            fabsf(b.wear_at(-PxTwoPi) - a.wear * n) < 1e-7f && b.wear_at(PxPi) == 0 &&
            fabsf(b.wear_at(PxPi / n) - b.wear_at(-PxPi / n)) < 1e-7f))
            throw std::runtime_error("Tread wear distribution, work or phase mismatch");
        b.clear_wear();
        if (b.wear != 0 || b.peak_wear() != 0) throw std::runtime_error("Tire replacement retained a flat spot");

        // Remove 1 mm at the top and bottom. At the road the remaining
        // crown compresses only the other 9 mm. The bead must stay fixed.
        using cage = car::tire_cage;
        cage mesh;
        mesh.initialize(0.30f, 0.20f);
        float loss[cage::sectors] = {0.001f};
        loss[cage::sectors / 2] = 0.001f;
        mesh.solve(cage::V(0, 1, 0), 0.29f, true, 2.2f, 200000, loss);
        if (!(fabsf(mesh.displacement[cage::index(cage::bands - 1, 1, 0)].y + 0.001f) < 1e-6f &&
            fabsf(mesh.displacement[cage::index(cage::bands - 1, 1, cage::sectors / 2)].y - 0.01f) < 1e-6f &&
            mesh.displacement[cage::index(0, 1, 0)].y == 0))
            throw std::runtime_error("Worn tire shape or road projection mismatch");
    }

    static void check_tread_heat(const car::car_preset& preset)
    {
        car::tire_thermal tire;
        const float initial = tire.core;
        const float shares[] = {0.2f, 0.3f, 0.5f};
        const float watts[car::tire_thermal::sectors] = {10000};
        // No initial temperature gradients. 30 J reaches the skin, 28 J the deeper rubber and 20 J the core.
        car::car_preset reference{};
        const float sample = car::tread_heat_capacity(reference, 1.0f / PxPi, 0.29f);
        if (!(fabsf(sample / (2.54f * 1600) - 1) < 0.01f &&
              fabsf(car::tread_heat_capacity(reference, 1.0f / PxPi, 0.145f) - sample / 2) < 0.01f))
            throw std::runtime_error("Tread thermal mass inconsistent with geometry");
        reference.tire_surface_heat_capacity = 2350;
        if (car::tread_heat_capacity(reference, 0.3f, 0.18f) != 2350)
            throw std::runtime_error("Authored tread capacity ignored");
        const float capacity = car::tread_heat_capacity(preset, preset.front_wheel_radius, preset.front_wheel_width);
        car::integrate_tire_thermal(tire, preset, capacity, shares, 0, watts, 2000, 0, 0.01f, initial, initial);
        float energy = 0;
        for (int z = 0; z < 3; ++z)
            energy += (0.1f * (tire.surface[z] - initial) + 0.9f * (tire.belt[z] - initial)) * capacity / 3;
        if (!(fabsf(energy - 58) < 0.5f && fabsf((tire.core - initial) * preset.tire_core_heat_capacity - 20) < 0.5f))
            throw std::runtime_error("Tire heat input not conserved");
    }

    // Integrate the contact shear strip by strip, without using either
    // analytic centroid. Include anisotropy, braking and full sliding.
    static void check_patch_width()
    {
        // Mathews Vayalat, Virginia Tech, static P205/60 R15 footprint
        // tables 5.1, 5.3 and 5.5. The same tire supplies the fit.
        car::car_preset tire;
        constexpr float loads[] = {3400, 4000, 4800};
        constexpr float measured[][3] = {{140, 150, 153}, {137, 148, 151}, {135, 144, 151}};
        for (int i = 0; i < 3; ++i)
        {
            const float pressure = (30 + i * 5) * 0.06894757f;
            for (int j = 0; j < 3; ++j)
            {
                const float mm = 1000 * car::tire_patch_width(tire, 0.205f, loads[j], pressure);
                if (!(fabsf(mm - measured[i][j]) < 4.0f))
                    throw std::runtime_error("Tire footprint width outside static fit tolerance");
            }
        }
        for (float share : {0.0f, tire.tire_belt_compliance_share, 1.0f})
        {
            for (float width : {0.3f, 1.0f, 1.3f})
            {
                const float stiffness = car::lateral_width_factor(width, share);
                if (!(fabsf(stiffness * ((1 - share) / width + share) - 1) < 1e-6f))
                    throw std::runtime_error("Belt and tread deflections do not sum to total shear");
            }
        }
        tire.tire_tread_width_ratio = 0.65f;
        if (car::tire_patch_width(tire, 0.2f, 0, 2) != 0 ||
            fabsf(car::tire_patch_width(tire, 0.2f, 10000, 2) - 0.13f) > 1e-6f)
            throw std::runtime_error("Tire contact width exceeds the available tread");
    }

    static void check_column(const car::car_preset& preset)
    {
        // Invert the spring stack independently. For a known applied
        // torque the bar deflection clips, but the shafts keep winding.
        for (float radius : {0.006f, 0.010f, 0.016f})
        {
            car::steering_column column;
            column.configure(preset, radius);
            const float stop = preset.steering_bar_stop * preset.steering_bar_stiffness;
            for (float torque : {-stop - 10, -stop, -stop * 0.5f, 0.0f, stop * 0.5f, stop, stop + 10})
            {
                const float shaft = torque / preset.steering_shaft_stiffness;
                const float bar = PxClamp(torque / preset.steering_bar_stiffness, -preset.steering_bar_stop, preset.steering_bar_stop);
                const float travel = (shaft + bar) * radius;
                const auto limits = column.limits(0);
                const float beyond = travel - PxClamp(travel, limits.lower, limits.upper);
                const float force = column.stiffness * travel + limits.stiffness * beyond;
                if (!(fabsf(force * radius - torque) < 1e-3f * PxMax(1.0f, fabsf(torque))))
                    throw std::runtime_error("Incorrect steering column rate or stop");
            }
        }
    }

    static void check_turn_moment()
    {
        // Square contact with equal bristle stiffness, C=60 kN/rad,
        // gives 3000 Nm/rad. Equivalent radius 0.05 m at 4000 N.
        const auto step_turn = [](float m, float rate, float speed, float use = 0.0f)
        {
            return car::tire_turn_moment(m, rate, speed, 0.01f, 0.15f, 0.15f, 60000, 60000, 4000, use);
        };
        const float projection = car::camber_spin_projection(-0.05f, 0.43f);
        const float effective = 0.2f + projection * 60.0f;
        const float turn = step_turn(0, effective, 18).moment;
        if (!(fabsf(effective + 1.51f) < 1e-5f && turn > 0 &&
              car::camber_spin_projection(0.05f, 0.43f) == -projection &&
              car::camber_spin_projection(0.05f, 1.0f) == 0 &&
              fabsf(turn * effective - (turn * 0.2f + turn * projection * 60.0f)) < 1e-4f))
            throw std::runtime_error("Incorrect camber spin coupling");
        const auto wind = step_turn(0, 1, 0);
        const auto hold = step_turn(wind.moment, 0, 0);
        const auto unwind = step_turn(hold.moment, -1, 0);
        const auto slide = step_turn(0, 10, 0);
        const auto rolling = step_turn(wind.moment, 0, 5);
        if (!(fabsf(wind.moment + 30) < 1e-4f && hold.moment == wind.moment &&
              wind.sliding_power == 0 && hold.sliding_power == 0 && fabsf(unwind.moment) < 1e-4f &&
              fabsf(slide.moment + 200) < 1e-4f && fabsf(slide.sliding_power - 2000.0f / 3) < 0.01f &&
              fabsf(step_turn(0, -10, 0, 0.8f).moment - 120) < 1e-4f && step_turn(0, 10, 0, 1).moment == 0 &&
              fabsf(rolling.moment + 15) < 1e-4f && rolling.moment == step_turn(wind.moment, 0, -5).moment))
            throw std::runtime_error("Tread twist, friction sharing or scrub work invalid");
    }

    static void check_brush_moment(const car::car_preset& preset)
    {
        auto p = preset;
        car::brush_tire_params brush;
        brush.patch_half_length = 0.075f;
        brush.stiffness_long = 90000;
        brush.stiffness_lat = 60000;
        constexpr float fx = 4400, fy = 4000;
        for (float shift : {-0.004f, 0.0f, 0.004f})
        for (float mu : {0.7f, 1.0f})
        for (float ratio : {-0.09f, 0.0f, 0.04f})
        for (float angle : {-0.24f, -0.05f, 0.015f, 0.11f})
        {
            p.tire_slide_friction_ratio = mu;
            float saturation = 0;
            const auto force = car::evaluate_brush_model(p, brush, ratio, angle, 0, 4000, fx, fy, 1, saturation, 1, 0, 0, shift);
            const double longitudinal = ratio < 0 ? ratio / (1.0 + ratio) : ratio;
            const double lateral = tan(angle) * (ratio < 0 ? 1.0 / (1.0 + ratio) : 1.0 - ratio);
            const double slip = hypot(longitudinal * brush.stiffness_long / fx, lateral * brush.stiffness_lat / fy) / 3;
            const double y = fabs(tan(angle)) * brush.stiffness_lat / (3 * fy);
            const double demand = 1 - pow(std::max(0.0, 1 - y), 3);
            const double ratio_x = longitudinal * brush.stiffness_long / (3 * fx * slip);
            const double sliding_x = fx * (1 - p.tire_cross_scrub_loss * demand * ratio_x * ratio_x);
            const double direction = lateral * fy / hypot(longitudinal * sliding_x, lateral * fy);
            constexpr int strips = 4096;
            const double tilt = 5.0 * shift / brush.patch_half_length;
            double sliding = 0, tilted_load = 0, weighted_speed = 0;
            for (int i = 0; i < strips; ++i)
            {
                const double t = (i + 0.5) / strips;
                if (t >= slip) break;
                const double weight = 6 * t * (1 - t);
                sliding += weight;
                tilted_load += weight * (1 + tilt * (2 * t - 1));
                weighted_speed += weight * (slip + 1 - 2 * t);
            }
            const double speed = weighted_speed / sliding;
            const double kinetic = mu + (1 - mu) / (1 + 0.25 * speed * speed);
            double moment = 0;
            for (int i = 0; i < strips; ++i)
            {
                const double t = (i + 0.5) / strips;
                const double shear = t < slip ? -fy * direction * kinetic * 6 * t * (1 - t) * (1 + tilt * (2 * t - 1)) * sliding / tilted_load
                    : -brush.stiffness_lat * lateral * 2 * (1 - t);
                moment -= shear * (1 - 2 * t) * brush.patch_half_length / strips;
            }
            if (!(fabs(moment - force.aligning_moment) < 0.025))
                throw std::runtime_error("Brush torque disagrees with integrated contact shear");
        }
    }

    // At full sliding the force must oppose motion and the slip vector
    // must be normal to the kinetic friction ellipse. Exercise unequal
    // friction limits even when the loaded preset happens to be isotropic.
    static void check_sliding_direction(const car::car_preset& preset)
    {
        car::brush_tire_params brush;
        brush.stiffness_long = brush.stiffness_lat = 100000;
        auto isotropic = preset;
        isotropic.tire_cross_scrub_loss = 0;
        // With equal stiffness and friction, rotating the practical slip
        // vector must rotate the force without changing its magnitude.
        auto magnitude = [&](float x, float y)
        {
            float saturation = 0;
            const auto force = car::evaluate_brush_model(isotropic, brush, x, atanf(y / (1 - x)), 0, 4000,
                4000, 4000, 1, saturation);
            return sqrtf(PxSqr(force.longitudinal) + PxSqr(force.lateral));
        };
        for (float slip : {0.03f, 0.09f, 0.15f, 0.4f})
        {
            const float axial = magnitude(slip, 0);
            const float diagonal = magnitude(0.6f * slip, 0.8f * slip);
            if (!(fabsf(axial - diagonal) <= 1e-5f * axial))
                throw std::runtime_error("Isotropic brush force depends on slip direction");
        }
        // A powered wheel crossing zero road speed or rotating against
        // travel must retain the direction of the actual slip velocity.
        for (float vx : {-3.0f, 0.0f, 0.25f})
        {
            constexpr float tread = 8, vy = 0.1f;
            float x, y;
            car::brush_slide_velocity(vx, vy, tread, tread, PxMin((tread - vx) / tread, 1.0f),
                atan2f(vy, PxMax(fabsf(vx), car::slip_angle_speed_floor)), 1, x, y);
            if (!(fabsf(x - (tread - vx)) < 1e-5f && fabsf(y - vy) < 1e-5f))
                throw std::runtime_error("Lost sliding direction near wheel reversal");
        }
        constexpr float mx = 4000, my = 3000;
        auto tire = preset;
        for (float loss : {0.0f, preset.tire_cross_scrub_loss, 0.95f})
        for (float x : {-1.0f, 0.0f, 1.0f})
        for (float y : {-1.0f, 0.0f, 1.0f})
        {
            if (x == 0 && y == 0) continue;
            float saturation = 0;
            tire.tire_cross_scrub_loss = loss;
            const auto force = car::evaluate_brush_model(tire, brush, 0.5f * x, 0.5f * y, 0, 4000, mx, my, 1,
                saturation, 1, x, y);
            const float fx = force.longitudinal, fy = force.lateral;
            if (x == 0 || y == 0)
            {
                const auto pure = car::evaluate_brush_model(isotropic, brush, 0.5f * x, 0.5f * y, 0, 4000, mx, my, 1,
                    saturation, 1, x, y);
                if (pure.longitudinal != fx || pure.lateral != fy || pure.aligning_moment != force.aligning_moment)
                    throw std::runtime_error("Combined scrub changed a pure-slip force or moment");
            }
            // At this slip the pure transverse brush is saturated when
            // y is nonzero. Compute the longitudinal share independently.
            const float ux = 0.5f * x / mx;
            const float uy = tanf(0.5f * y) * (x > 0 ? 0.5f : 1.0f) / my;
            const float share = ux * ux / (ux * ux + uy * uy);
            const float limit = mx * (y == 0 ? 1.0f : 1.0f - loss * share);
            const float normal_error = fx * y / (limit * limit) + fy * x / (my * my);
            if (!(saturation >= 1 && fx * x - fy * y > 0 && PxSqr(fx / limit) + PxSqr(fy / my) <= 1.00001f &&
                  fabsf(normal_error) * mx < 1e-5f))
                throw std::runtime_error("Sliding tire force violates friction ellipse");
        }
    }

    // Distance to 1-exp(-1) of the steady longitudinal force after a
    // slip step. Compare with the reduced-play fit in TU/e Fig. 7.6.
    void longitudinal_response(car::Simulation& vehicle) const
    {
        std::ofstream csv(traces / "longitudinal_response.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "road_slip,reference_fit_m,reference_tire_sim_m,front_tire_sim_m\n";
        const auto& p = vehicle.get_spec();
        constexpr float load = 3700, vx = 10.0f, step = 0.00005f;
        // Nominal Toyo geometry and small-slip slope from Table I.1.
        auto reference = p;
        reference.tire_vertical_stiffness = 213000;
        reference.tire_pressure_optimal = 2.5f;
        reference.load_reference = load;
        reference.tire_slide_friction_ratio = 1;
        constexpr float radius = 0.3173f, width = 0.195f;
        reference.tread_stiffness_long = 27.5806f * 213000 / (2 * radius * width);
        const auto ref = car::evaluate_brush_params(reference, radius, width, load, 1);
        const auto front = car::evaluate_brush_params(p, p.front_wheel_radius, p.front_wheel_width, load, 1);
        constexpr float steps[] = {-0.10f, -0.05f, -0.02f, -0.01f, 0.01f, 0.02f, 0.05f, 0.10f};
        constexpr float fitted[] = {0.13f, 0.26f, 0.50f, 0.78f, 0.90f, 0.62f, 0.32f, 0.15f};
        for (int i = 0; i < 8; ++i)
        {
            const float slip = steps[i] / (1 + PxMax(steps[i], 0.0f));
            auto response = [&](const car::car_preset& tire, const car::brush_tire_params& brush, float peak)
            {
                float saturation = 0;
                car::wheel w{};
                auto force = [&](float ratio)
                {
                    return car::evaluate_brush_model(tire, brush, ratio, 0, 0, load, peak, peak, 1, saturation);
                };
                const float target = fabsf(force(slip).longitudinal) * (1 - expf(-1.0f));
                saturation = 0;
                for (int j = 1; j <= 20000; ++j)
                {
                    vehicle.relax_tire_slip(w, slip, 0, vx, vx * (1 + steps[i]), step, vx, brush, saturation);
                    const auto result = force(w.slip_ratio);
                    w.longitudinal_fraction = result.longitudinal_fraction;
                    if (fabsf(result.longitudinal) >= target) return j * step * vx;
                }
                return -1.0f;
            };
            csv << steps[i] << ',' << fitted[i] << ',' << response(reference, ref, 1.0157f * load) << ',';
            if (p.tire_model_type == static_cast<int>(car::tire_model::brush))
                csv << response(p, front, p.tire_friction * vehicle.load_sensitive_grip(load) * fabsf(p.long_D));
            csv << '\n';
        }
    }

    // Isolate the laboratory comparison from the selected car. Only tire
    // functions are called here, so no actors or scene are needed.
    void reference_lateral_response() const
    {
        car::Simulation bench;
        auto& p = bench.get_spec();
        p.tire_model_type = static_cast<int>(car::tire_model::brush);
        p.front_wheel_radius = 0.381f * 0.5f + 0.205f * 0.65f;
        p.front_wheel_width = 0.205f;
        p.tire_pressure_optimal = 2.3f;
        p.tire_optimal_temp = 60;
        p.load_reference = 4000;
        p.tire_relaxation_length = -0.14f + 0.00019f * p.load_reference - 1.6e-8f * PxSqr(p.load_reference);
        // Unreported construction properties are estimates. A 54 kN/rad
        // initial slope allows for softening over the 2 degree excitation.
        p.tire_vertical_stiffness = 200000;
        p.tread_stiffness_lat = 54000 * p.tire_vertical_stiffness /
            (2 * p.front_wheel_radius * p.front_wheel_width * p.load_reference);
        p.tire_friction = p.lat_D = p.long_D = 1;
        p.load_sensitivity = 0.9f;
        p.tire_slide_friction_ratio = 0.85f;
        lateral_response(bench, "reference_lateral_response.csv");
    }

    // Reproduce the excitation grid in Sensors 22 (2022), 6380, eq. 6.
    // Infer first-order equivalent length from the fundamental of lateral force.
    void lateral_response(car::Simulation& vehicle, const char* name = "lateral_response.csv") const
    {
        const auto& p = vehicle.get_spec();
        const bool use_brush = p.tire_model_type == static_cast<int>(car::tire_model::brush);
        std::ofstream csv(traces / name);
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "load_n,speed_kmh,phase_lag_deg,length_m,reference_fit_m,stiffness_n_rad,reference_stiffness_n_rad\n";
        constexpr int samples = 1000;
        constexpr float omega = 2.0f * PxPi;
        for (float load : {2000.f, 3000.f, 4000.f, 5000.f, 6000.f})
        for (int kmh : {30, 40, 50, 60, 70})
        {
            const float vx = kmh / 3.6f;
            const auto condition = vehicle.get_tire_condition_modifiers(60, 60, 0, load, 2.3f);
            const auto brush = use_brush ? car::evaluate_brush_params(p, p.front_wheel_radius, p.front_wheel_width,
                load, condition.stiffness, 2.3f) : car::brush_tire_params{};
            const float grip = p.tire_friction * vehicle.load_sensitive_grip(load) * condition.peak_grip;
            const float mx = grip * fabsf(p.long_D), my = grip * fabsf(p.lat_D) * vehicle.get_camber_grip_factor(0);
            car::wheel w{};
            w.condition_relaxation = condition.relaxation;
            float saturation = 0;
            double in_phase = 0, quadrature = 0;
            for (int i = 0; i < 4 * samples; ++i)
            {
                // Midpoint input over the step, force sampled at its end.
                const float angle = 2 * PxPi / 180 * sinf(omega * (i + 0.5f) / samples);
                vehicle.relax_tire_slip(w, 0, angle, vx / cosf(angle), vx, 1.0f / samples,
                    vx, brush, saturation);
                const auto force = use_brush
                    ? car::evaluate_brush_model(p, brush, 0, w.slip_angle, 0, load, mx, my, 1, saturation)
                    : car::evaluate_magic_formula(p, 0, w.slip_angle, 0, load, mx, my, condition.stiffness, 1);
                if (i < 2 * samples) continue;
                const float phase = omega * (i + 1) / samples;
                in_phase -= force.lateral * sinf(phase);
                quadrature -= force.lateral * cosf(phase);
            }
            if (!(in_phase > 0 && std::isfinite(quadrature)))
                throw std::runtime_error("Invalid tire response");
            const double length = -vx * quadrature / (omega * in_phase);
            const double reference = -0.14 + 0.021 * vx + 0.00019 * load - 1.6e-8 * load * load;
            // Two full periods leave N times the fundamental amplitude.
            // Recover the first-order DC gain by removing cos(phase).
            const double stiffness = (in_phase * in_phase + quadrature * quadrature) /
                (in_phase * samples * (2 * PxPi / 180));
            csv << load << ',' << kmh << ',' << atan2(-quadrature, in_phase) * 180 / PxPi
                << ',' << length << ',' << reference << ',' << stiffness
                << ',' << 52000 * sin(2.7 * atan(0.00011 * load)) << '\n';
        }
    }

    // Isolate the steady tire law from heat, relaxation, suspension and driver input.
    // KIT dry drum test, 205/55 R17. Pure-slip slopes and peaks fitted
    // at 4 kN only. Keep the reference construction off the vehicle.
    void reference_tire_sweep() const
    {
        car::Simulation bench;
        auto& p = bench.get_spec();
        p.tire_model_type = static_cast<int>(car::tire_model::brush);
        p.front_wheel_radius = p.rear_wheel_radius = 2.015f / PxTwoPi;
        p.front_wheel_width = p.rear_wheel_width = 0.205f;
        p.load_reference = 4000;
        p.tire_pressure_optimal = 2.4f;
        const float deflection = p.front_wheel_radius - 0.30595f;
        p.tire_vertical_stiffness = p.load_reference / deflection;
        const float area = 2 * p.front_wheel_radius * deflection * p.front_wheel_width;
        p.tread_stiffness_lat = 82497 / area;
        p.tread_stiffness_long = 134200 / area;
        p.lat_D = 4078.59f / p.load_reference;
        p.long_D = 4512.03f / p.load_reference;
        p.tire_friction = p.rear_grip_ratio = p.self_align_gain = 1;
        p.load_sensitivity = 0.9f;
        p.tire_slide_friction_ratio = 0.85f;
        p.camber_thrust_coeff = 0;
        p.rolling_resistance = 0;
        tire_sweep(bench, true);
        lateral_speed_sweep(bench);
        longitudinal_speed_sweep(bench);
    }

    // Vary the relative speed of the road and tread, keeping the load,
    // pressure and tire state fixed. A second evaluation at unit kinetic
    // scale isolates the effect of sliding speed from the steady curve.
    void longitudinal_speed_sweep(car::Simulation& bench) const
    {
        const auto& p = bench.get_spec();
        std::ofstream csv(traces / "longitudinal_speed.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "test,load_n,pressure_kpa,speed_kmh,skid_pct,fx_n,constant_fx_n\n";
        auto sweep = [&](const char* test, float radius, float width, float load, float pressure, int speed)
        {
            const auto brush = car::evaluate_brush_params(p, radius, width, load, 1, pressure);
            const float grip = p.tire_friction * bench.load_sensitive_grip(load);
            const float limit = grip * p.long_D;
            for (int skid = 1; skid <= 100; ++skid)
            {
                const float slip = -0.01f * skid;
                const float velocity = slip * (speed / 3.6f);
                const float scale = car::longitudinal_slide_factor(velocity, car::surface_asphalt, 0);
                auto force = [&](float factor)
                {
                    float saturation = 0;
                    return car::evaluate_brush_model(p, brush, slip, 0, 0, load, limit, grip * p.lat_D,
                        1, saturation, 1, 0, 0, 0, factor).longitudinal;
                };
                const float fx = force(scale), constant = force(1);
                if (!(constant <= fx && fx < 0 && scale == car::longitudinal_slide_factor(-velocity, car::surface_asphalt, 0)
                    && car::longitudinal_slide_factor(velocity, car::surface_ice, 0) == 1))
                    throw std::runtime_error("Unexpected longitudinal sliding force");
                csv << test << ',' << load << ',' << pressure * 100 << ',' << speed << ',' << skid << ','
                    << fx << ',' << constant << '\n';
            }
        };
        // de Hoogh Fig. 4.16. The size in the caption and the pressure
        // in Table 4.1 define the setup. The tire brand is ambiguous.
        for (int speed : {30, 60, 90})
            sweep("near_lock", 0.5f * 15 * 0.0254f + 0.65f * 0.165f, 0.165f, 6000, 2.5f, speed);
        // TRL PPR496, p. 10. Match 195/55 R15 dimensions and trailer
        // setup. No P6 force coefficients are inferred from the targets.
        for (int speed : {32, 64, 100})
            sweep("trailer", 0.5f * 15 * 0.0254f + 0.55f * 0.195f, 0.195f, 494 * 9.80665f, 2.1f, speed);
    }

    // Compare changes within each tire/load pair. Absolute grip and
    // cornering stiffness differ between constructions and test surfaces.
    void lateral_speed_sweep(car::Simulation& bench) const
    {
        const auto& p = bench.get_spec();
        std::ofstream csv(traces / "lateral_speed.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "load_n,speed_kmh,peak_fy_n,peak_angle_deg,stiffness_n_rad\n";
        for (float load : {2000.f, 4000.f, 6000.f})
        {
            const auto brush = car::evaluate_brush_params(p, p.front_wheel_radius, p.front_wheel_width,
                load, 1, p.tire_pressure_optimal);
            const float grip = p.tire_friction * bench.load_sensitive_grip(load);
            float previous = 0;
            for (int speed : {30, 60, 90})
            {
                const float factor = car::lateral_speed_factor(speed / 3.6f);
                auto force = [&](float angle)
                {
                    float saturation = 0;
                    return -car::evaluate_brush_model(p, brush, 0, angle, 0, load, grip * p.long_D,
                        grip * p.lat_D * factor, 1, saturation).lateral;
                };
                float peak = 0, degrees = 0;
                for (int i = 1; i <= 400; ++i)
                {
                    const float fy = force(i * 0.05f * PxPi / 180);
                    if (fy > peak) { peak = fy; degrees = i * 0.05f; }
                }
                const float stiffness = force(1e-5f) / 1e-5f;
                if (!(fabsf(stiffness / brush.stiffness_lat - 1) < 0.001f && peak > 0 &&
                    (speed == 30 || (peak < previous && peak > 0.94f * previous))))
                    throw std::runtime_error("Unexpected lateral speed response");
                csv << load << ',' << speed << ',' << peak << ',' << degrees << ',' << stiffness << '\n';
                previous = peak;
            }
        }
    }

    void tire_sweep(car::Simulation& vehicle, bool reference = false) const
    {
        const auto& p = vehicle.get_spec();
        std::ofstream csv(traces / (reference ? "reference_tire_sweep.csv" : "tire_sweep.csv"));
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "axle,load_n,camber_deg,slip_angle_deg,road_slip,fx_n,fy_n,trail_m,align_nm,patch_length_m,patch_width_m";
        if (reference) csv << ",stiffness_long_n,stiffness_lat_n_rad,limit_long_n,limit_lat_n,slide_ratio,speed_kmh";
        csv << '\n';
        constexpr float drum_speed_kmh = 80;
        for (bool rear : {false, true})
        for (float load : {1250.0f, 2000.0f, 4000.0f, 6000.0f, 8000.0f})
        {
            if (reference && (rear || load == 2000 || load == 8000)) continue;
            const float grip = p.tire_friction * vehicle.load_sensitive_grip(load) * (rear ? p.rear_grip_ratio : 1.0f);
            const float mx = grip * fabsf(p.long_D);
            const auto brush = car::evaluate_brush_params(p, rear ? p.rear_wheel_radius : p.front_wheel_radius,
                rear ? p.rear_wheel_width : p.front_wheel_width, load, 1.0f, p.tire_pressure_optimal);
            auto sample = [&](float degrees, float inclination, float kappa)
            {
                // External convention (wheel speed - road speed) / road speed.
                const float slip = kappa / (1.0f + PxMax(0.0f, kappa));
                const float angle = degrees * PxPi / 180.0f, camber = inclination * PxPi / 180.0f;
                const float my = grip * fabsf(p.lat_D) * vehicle.get_camber_grip_factor(camber);
                float saturation = 0;
                const bool use_brush = p.tire_model_type == static_cast<int>(car::tire_model::brush);
                const float shift = kappa > -1 ? p.rolling_resistance * (rear ? p.rear_wheel_radius : p.front_wheel_radius) : 0;
                const float kinetic_scale = reference ? car::longitudinal_slide_factor(kappa * (drum_speed_kmh / 3.6f), car::surface_asphalt, 0) : 1;
                const auto force = use_brush
                    ? car::evaluate_brush_model(p, brush, slip, angle, camber, load, mx, my, 1, saturation, 1, 0, 0, shift, kinetic_scale)
                    : car::evaluate_magic_formula(p, slip, angle, camber, load, mx, my, 1, 1);
                const float shear = force.lateral - force.camber;
                const float trail = use_brush
                    ? (fabsf(shear) > 1e-3f ? -force.aligning_moment / shear : car::evaluate_brush_trail(brush.patch_half_length, saturation))
                    : car::evaluate_pneumatic_trail(p, angle, load, 1);
                const float moment = use_brush ? force.aligning_moment : -shear * trail;
                const float scale = PxMax(1.0f, sqrtf(PxSqr(force.longitudinal / PxMax(mx, 1.0f)) + PxSqr(force.lateral / PxMax(my, 1.0f))));
                csv << (rear ? "rear" : "front") << ',' << load << ',' << inclination << ',' << degrees << ',' << kappa
                    << ',' << force.longitudinal / scale << ',' << force.lateral / scale << ',' << trail << ','
                    << moment * p.self_align_gain / scale << ',' << 2 * brush.patch_half_length << ',' << brush.patch_width;
                if (reference) csv << ',' << brush.stiffness_long << ',' << brush.stiffness_lat << ',' << mx << ',' << my
                    << ',' << p.tire_slide_friction_ratio << ',' << drum_speed_kmh;
                csv << '\n';
            };
            for (int i = -32; i <= 32; ++i)
                for (float inclination : {-1.0f, 0.0f, 1.0f})
                    if (!reference || inclination == 0) sample(i * 0.5f, inclination, 0);
            for (int i = -100; i <= 52; ++i)
            {
                for (float degrees : {0.0f, 1.0f, 5.0f}) sample(degrees, 0, i * 0.01f);
                // Recorded KIT slip angles differ from the nominal commands.
                if (reference && load == 1250)
                    for (float degrees : {1.26f, 1.28f, 6.05f, 6.06f}) sample(degrees, 0, i * 0.01f);
                if (reference && load == 4000)
                    for (float degrees : {1.14f, 1.15f, 5.55f, 5.56f}) sample(degrees, 0, i * 0.01f);
                if (reference && load == 6000)
                    for (float degrees : {1.08f, 5.18f}) sample(degrees, 0, i * 0.01f);
            }
        }
    }

    // Same driver inputs available in the game. Hold the service brake,
    // bring up the engine, then let the automatic clutch take up the load.
    // Use pedal changes only. Preserve the full-throttle staged result as
    // a separate stress test even when it produces sustained wheelspin.
    void launch_sweep(const car::car_preset& preset) const
    {
        std::ofstream csv(traces / "launch_sweep.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "release_rpm,initial_pedal,ramp_s,staged_60mph_s,staged_60mph_1ft_s,staged_3_to_60mph_s,staged_peak_body_slip_deg"
               ",hold_s,first_upshift_kmh,first_upshift_max_slip,upshifts,downshifts,limiter_s,first_locked_s,first_clutch_heat_kj,reengage_s,reengage_peak_slip,reengage_heat_kj\n";
        for (float initial : {0.75f, 0.5f})
        for (float ramp : {1.0f, 2.0f})
        {
            staged_start(preset, csv, initial, ramp);
            csv << '\n';
        }
        // A fixed pedal hold exposes spin-induced shifts that the normal
        // rpm-targeted release can miss. Leave the reference run unchanged.
        staged_start(preset, csv, 1, 0, true);
        csv << '\n';
    }

    static constexpr int staged_speeds[] = {40, 60, 80, 100, 120, 130, 140, 160, 180, 200, 220, 230, 240, 260};
    static constexpr int staged_mph[] = {30, 40, 50, 70, 80, 90, 130};
    static_assert(staged_mph[0] == 30, "The launch rpm and clutch heat window ends at the first split");

    static void staged_header(std::ostream& out, bool grid)
    {
        out << ",staged_60mph_s,staged_60mph_1ft_s,staged_3_to_60mph_s,staged_peak_body_slip_deg";
        if (grid)
            out << ",staged_100kmh_s,clutch_heat_kj";
        else
        {
            for (int speed : staged_speeds) out << ",staged_" << speed << "kmh_s";
            out << ",staged_100mph_s,staged_quarter_mile_s,staged_400m_s,staged_400m_kmh,staged_1000m_s,staged_1000m_kmh,staged_trap_kmh";
        }
        for (int speed : staged_mph)
            if (!grid || speed < 60) out << ",staged_" << speed << "mph_s";
        out << ",shaft_60mph_wheel_work_j,shaft_60mph_gap_j,shaft_60mph_abs_gap_j,staged_60mph_upshifts"
               ",staged_30mph_min_rpm,staged_30mph_clutch_heat_kj";
    }

    void staged_start(const car::car_preset& preset, std::ostream& out, float initial = 1, float ramp = 0,
        bool fixed_hold = false, float redline_fraction = -1, bool terminal = false) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        const bool diagnostics = fixed_hold || ramp > 0;
        if (fixed_hold) record(vehicle, "launch_hold.csv");
        else if (!diagnostics && !terminal) record(vehicle, "staged.csv");
        vehicle.set_brake(0.7f);
        for (int i = 0; i * dt < 0.35f; ++i) step(vehicle);
        const bool governed = preset.launch_control_rpm > 0 && preset.tc_enabled && preset.assists.traction_control_level > 0;
        vehicle.set_throttle(governed && !fixed_hold ? 1.0f : 0.75f);
        const float standard = governed ? 0.99f * preset.launch_control_rpm : PxMin(preset.engine_peak_torque_rpm, 0.5f * preset.engine_redline_rpm);
        // A different driver can release earlier but cannot bypass a launch governor.
        const bool grid = redline_fraction >= 0;
        const float target = redline_fraction > 0 ?
            PxMin(redline_fraction * preset.engine_redline_rpm, governed ? standard : preset.engine_redline_rpm) : standard;
        float speed = 0;
        int held = 0;
        while (fixed_hold ? held < int(roundf(0.6f / dt)) : (held * dt < 2 && vehicle.get_current_engine_rpm() < target))
        {
            speed = step(vehicle);
            ++held;
        }
        if (diagnostics) out << vehicle.get_current_engine_rpm() << ',' << initial << ',' << ramp;
        if (grid) out << ',' << target << ',' << vehicle.get_current_engine_rpm() << ',' << held * dt;
        if (!fixed_hold && (speed > 0.1f || vehicle.get_current_engine_rpm() < target))
        {
            out << ",-1,-1,-1,-1";
            if (grid) out << ",-1,-1";
            else if (diagnostics) out << ',' << held * dt << ",-1,-1,-1,-1,-1,-1,-1,-1,-1,-1";
            else
            {
                for (int kmh : staged_speeds) out << ",-1";
                out << ",-1,-1,-1,-1,-1,-1,-1";
            }
            if (!diagnostics)
                for (int speed : staged_mph)
                    if (!grid || speed < 60) out << ",-1";
            if (!diagnostics) out << ",-1,-1,-1,-1,-1,-1";
            if (terminal) out << ",-1,-1,-1,0";
            return;
        }
        int gear = vehicle.get_current_gear(), up = 0, down = 0, limited = 0;
        float first_speed = -1, first_slip = -1, reengage_slip = -1;
        int locked = 0, reengage = 0;
        const double release_heat = vehicle.get_clutch_heat_j();
        float minimum_rpm = vehicle.get_current_engine_rpm();
        double launch_heat = 0;
        double first_heat = 0, shift_heat = 0, reengage_heat = -1;
        const auto write_shifts = [&]()
        {
            if (diagnostics)
                out << ',' << held * dt << ',' << first_speed << ',' << first_slip << ',' << up << ',' << down << ',' << limited * dt
                    << ',' << locked * dt << ',' << first_heat << ',' << reengage * dt << ',' << reengage_slip << ',' << reengage_heat;
        };
        vehicle.set_brake(0);
        vehicle.set_throttle(initial);
        float distance = 0, rollout = -1, three_mph = -1, peak_slip = 0;
        float sixty = -1, hundred_mph = -1, quarter = -1;
        // Differential-weighted wheel speed, in the same frame as the
        // driveshaft. Read the actual actors after fetchResults.
        const auto axle_speed = [&]()
        {
            const auto& corners = vehicle.get_multibody_state().corners;
            const float front = vehicle.active_drivetrain() == 2 ? preset.torque_split_front :
                                (vehicle.active_drivetrain() == 1 ? 1.0f : 0.0f);
            double speed = 0;
            for (int w = 0; w < car::wheel_count; ++w)
            {
                const auto* wheel = corners[w].wheel_body;
                const auto axis = wheel->getGlobalPose().q.rotate(PxVec3(1, 0, 0));
                const float share = 0.5f * (w < 2 ? front : 1.0f - front);
                speed += static_cast<double>(share) * wheel->getAngularVelocity().dot(axis);
            }
            return speed;
        };
        double last_axle = axle_speed(), work = 0, gap = 0, abs_gap = 0;
        float times[std::size(staged_speeds)];
        for (float& time : times) time = -1;
        float splits[std::size(staged_mph)];
        for (float& time : splits) time = -1;
        float t400 = -1, v400 = -1, t1000 = -1, v1000 = -1;
        constexpr float quarter_mile = 402.336f;
        constexpr float trap_length = 66 * 0.3048f;
        float trap_entry = -1;
        constexpr float start = 3 * 0.44704f;
        constexpr float finish = 60 * 0.44704f;
        float hundred_kmh = -1;
        const int window = PxMax(1, int(roundf(5 / dt)));
        double speed_sum = 0;
        float previous = -1, sustained = -1, best = -1, elapsed = 0;
        int stable = 0;
        for (int i = 0; i * dt < (terminal ? 180 : 40); ++i)
        {
            if (ramp > 0) vehicle.set_throttle(initial + (1 - initial) * PxMin(i * dt / ramp, 1.0f));
            const float last = speed;
            const double previous_heat = vehicle.get_clutch_heat_j();
            speed = step(vehicle);
            if (!diagnostics && splits[0] < 0)
            {
                // The first mph split ends the launch window. Include the
                // crossing step and exclude heat from the brake hold.
                minimum_rpm = PxMin(minimum_rpm, vehicle.get_current_engine_rpm());
                launch_heat = (vehicle.get_clutch_heat_j() - release_heat) / 1000;
            }
            if (!diagnostics && sixty < 0)
            {
                const double next = axle_speed();
                const double received = 0.5 * (last_axle + next) * vehicle.get_shaft_output_impulse();
                const double residual = received - vehicle.get_shaft_output_work();
                work += received;
                gap += residual;
                abs_gap += std::abs(residual);
                last_axle = next;
            }
            // Count the selector event even if the car crosses 60 during
            // clutch take-up. Neutral to first is part of staging.
            const int next_gear = vehicle.get_current_gear();
            if (sixty < 0 && gear >= 2 && next_gear > gear)
            {
                if (up == 0 && diagnostics)
                {
                    first_speed = speed * 3.6f;
                    for (int w = 0; w < car::wheel_count; ++w)
                        first_slip = PxMax(first_slip, fabsf(vehicle.get_wheel_slip_ratio(w)));
                }
                ++up;
            }
            if (diagnostics)
            {
                if (next_gear < gear) ++down;
                if (up == 0)
                {
                    const float rpm = vehicle.get_gearbox_input_angular_velocity() * 60 / PxTwoPi;
                    if (next_gear == 2 && vehicle.get_clutch() > 0 && fabsf(vehicle.get_current_engine_rpm() - rpm) < 2) ++locked;
                    first_heat = (vehicle.get_clutch_heat_j() - release_heat) / 1000;
                }
                else if (up == 1 && down == 0 && !vehicle.get_is_shifting() && reengage * dt < 0.5f)
                {
                    if (reengage == 0) shift_heat = previous_heat;
                    ++reengage;
                    reengage_heat = (vehicle.get_clutch_heat_j() - shift_heat) / 1000;
                    for (int w = 0; w < car::wheel_count; ++w)
                        reengage_slip = PxMax(reengage_slip, PxMax(0.0f, vehicle.get_wheel_slip_ratio(w)));
                }
                if (vehicle.get_rev_limiter_active()) ++limited;
            }
            gear = next_gear;
            if (sixty < 0 && speed > 1.0f)
            {
                const auto* body = vehicle.get_body();
                const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
                peak_slip = PxMax(peak_slip, fabsf(atan2f(local.x, local.z)) * 180 / PxPi);
            }
            const auto crossing = [&](float target, float& time)
            {
                if (time < 0 && last < target && speed >= target)
                    time = (i + (target - last) / (speed - last)) * dt;
            };
            crossing(start, three_mph);
            crossing(finish, sixty);
            for (size_t j = 0; j < std::size(staged_mph); ++j)
                crossing(staged_mph[j] * 0.44704f, splits[j]);
            if (grid)
            {
                crossing(100 / 3.6f, hundred_kmh);
                if (hundred_kmh >= 0) break;
            }
            for (size_t j = 0; j < std::size(staged_speeds); ++j)
                crossing(staged_speeds[j] / 3.6f, times[j]);
            crossing(100 * 0.44704f, hundred_mph);
            const float travel = dt * (last + speed) * 0.5f;
            if (rollout < 0 && distance + travel >= 0.3048f)
                rollout = (i + (0.3048f - distance) / travel) * dt;
            if (trap_entry < 0 && distance + travel >= quarter_mile - trap_length)
                trap_entry = (i + (quarter_mile - trap_length - distance) / travel) * dt;
            if (quarter < 0 && distance + travel >= quarter_mile)
                quarter = (i + (quarter_mile - distance) / travel) * dt;
            auto standing = [&](float metres, float& time, float& exit_speed)
            {
                if (time < 0 && distance + travel >= metres && travel > 0)
                {
                    const float fraction = (metres - distance) / travel;
                    time = (i + fraction) * dt;
                    exit_speed = (last + fraction * (speed - last)) * 3.6f;
                }
            };
            standing(400, t400, v400);
            standing(1000, t1000, v1000);
            distance += travel;
            if (terminal)
            {
                // Average over limiter cycling. A single tall-gear change
                // or transient overshoot is not a terminal speed.
                speed_sum += 0.5 * (last + speed);
                if ((i + 1) % window == 0)
                {
                    elapsed = (i + 1) * dt;
                    sustained = float(speed_sum * 3.6 / window);
                    speed_sum = 0;
                    best = PxMax(best, sustained);
                    stable = elapsed >= 40 && sustained > 0 && fabsf(sustained - previous) < 0.25f ? stable + 1 : 0;
                    previous = sustained;
                    if (stable >= 3) break;
                }
                continue;
            }
            // Some cars cross a published speed only after the standing kilometre.
            if (diagnostics ? sixty >= 0 : (times[std::size(staged_speeds) - 1] >= 0 && t1000 >= 0)) break;
        }
        if (sixty >= 0 && rollout >= 0 && three_mph >= 0)
            out << ',' << sixty << ',' << sixty - rollout << ',' << sixty - three_mph << ',' << peak_slip;
        else
            out << ",-1,-1,-1,-1";
        if (grid)
            out << ',' << hundred_kmh << ',' << (vehicle.get_clutch_heat_j() - release_heat) / 1000;
        else if (!diagnostics)
        {
            for (float time : times) out << ',' << time;
            out << ',' << hundred_mph << ',' << quarter << ',' << t400 << ',' << v400 << ',' << t1000 << ',' << v1000;
            out << ',' << (trap_entry >= 0 && quarter > trap_entry ? 3.6f * trap_length / (quarter - trap_entry) : -1);
        }
        if (!diagnostics)
            for (size_t j = 0; j < std::size(staged_mph); ++j)
                if (!grid || staged_mph[j] < 60) out << ',' << splits[j];
        if (!diagnostics)
        {
            if (sixty >= 0) out << ',' << work << ',' << gap << ',' << abs_gap << ',' << up;
            else out << ",-1,-1,-1,-1";
            if (splits[0] >= 0) out << ',' << minimum_rpm << ',' << launch_heat;
            else out << ",-1,-1";
        }
        write_shifts();
        if (terminal) out << ',' << best << ',' << sustained << ',' << elapsed << ',' << int(stable >= 3);
    }

    float rolling_start(const car::car_preset& preset) const
    {
        constexpr float mph = 0.44704f;
        car::Simulation vehicle;
        initialize(vehicle, preset);
        record(vehicle, "rolling.csv");
        // Approach under power so the shafts, clutch and engine are in
        // their normal running state at the start of the timed interval.
        float speed = 0;
        // Some engines idle faster than 5 mph in first. Bring the car up
        // gently and start the clock on a low-pedal crossing, without
        // dragging the brakes against the idle controller.
        // Integrate the speed error on approach. A fixed 12% pedal at
        // the crossing can settle below 5 mph against the engine losses.
        float trim = 0.12f;
        for (int i = 0; i * dt < 15 && speed < 5 * mph; ++i)
        {
            const float error = 5 * mph - speed;
            trim = PxMin(0.25f, trim + 0.08f * error * dt);
            vehicle.set_throttle(PxMin(0.25f, trim + 0.08f * error));
            speed = step(vehicle);
        }
        if (fabsf(speed - 5 * mph) > 0.1f * mph) return -1;
        vehicle.set_throttle(1);
        for (int i = 0; i * dt < 40; ++i)
        {
            const float last = speed;
            speed = step(vehicle);
            if (speed >= 60 * mph)
                return (i + (60 * mph - last) / (speed - last)) * dt;
        }
        return -1;
    }

    // Drives into static obstacles that appear six metres ahead once the car is at speed.
    // A kerb or a bumpy climb must cost a little speed, a wall must still stop the car.
    void obstacles(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        struct piece { PxVec3 half, center; float pitch; }; // center.z is measured from the near edge line
        struct layout { const char* name; std::vector<piece> pieces; bool mesh; };
        std::vector<layout> layouts;
        for (float height : {0.10f, 0.15f, 0.20f, 0.25f})
        {
            static const char* names[] = {"kerb_10", "kerb_15", "kerb_20", "kerb_25"};
            const int index = static_cast<int>((height - 0.10f) / 0.05f + 0.5f);
            layouts.push_back({names[index], {{PxVec3(6, height * 0.5f, 20), PxVec3(0, height * 0.5f, 20), 0}}, false});
        }
        layouts.push_back({"kerb_15_mesh", {{PxVec3(6, 0.075f, 20), PxVec3(0, 0.075f, 20), 0}}, true});
        layouts.push_back({"rock_20", {{PxVec3(0.2f, 0.1f, 0.2f), PxVec3(0.1f, 0.1f, 0.2f), 0}}, false});
        // slabs whose top edge starts at the ground line, 25 degrees with and without steps on it
        const float grade = 25.0f * PxPi / 180.0f;
        const piece ramp = {PxVec3(6, 1.0f, 5.0f), PxVec3(0, 5.0f * sinf(grade) - cosf(grade), 5.0f * cosf(grade) + sinf(grade)), -grade};
        layouts.push_back({"hill_25deg", {ramp}, true});
        layout lumpy = {"hill_25deg_lumpy", {ramp}, true};
        for (float along : {2.0f, 4.0f, 6.0f})
            lumpy.pieces.push_back({PxVec3(6, 0.15f, 0.3f), PxVec3(0, along * sinf(grade), along * cosf(grade)), -grade});
        layouts.push_back(lumpy);
        layouts.push_back({"wall_45", {{PxVec3(6, 0.225f, 2), PxVec3(0, 0.225f, 2), 0}}, false});
        layouts.push_back({"wall_150", {{PxVec3(6, 0.75f, 2), PxVec3(0, 0.75f, 2), 0}}, true});

        auto* surface = params.physics->createMaterial(0.8f, 0.7f, 0);
        for (const layout& test : layouts)
        {
            for (float kmh : {10.0f, 30.0f, 60.0f, 100.0f})
            {
                car::Simulation vehicle;
                initialize(vehicle, preset);
                float speed = 0;
                for (int i = 0; i * dt < 30 && speed * 3.6f < kmh; ++i)
                {
                    vehicle.set_throttle(kmh < 20 ? 0.25f : 0.8f);
                    speed = step(vehicle);
                }

                const auto forward_speed = [&]() { return vehicle.get_body()->getLinearVelocity().z; };
                const float line = vehicle.get_body()->getGlobalPose().p.z + origin.offset.z + preset.length * 0.5f + 6.0f;
                auto* actor = params.physics->createRigidStatic(PxTransform(PxVec3(0, 0, line - origin.offset.z)));
                for (const piece& p : test.pieces)
                {
                    PxShape* shape = nullptr;
                    PxTriangleMesh* mesh = nullptr;
                    if (test.mesh)
                    {
                        PxVec3 points[8];
                        for (int i = 0; i < 8; ++i) points[i] = PxVec3(i & 1 ? p.half.x : -p.half.x, i & 2 ? p.half.y : -p.half.y, i & 4 ? p.half.z : -p.half.z);
                        const PxU32 indices[36] = {0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5};
                        PxTriangleMeshDesc mesh_desc;
                        mesh_desc.points.count = 8; mesh_desc.points.stride = sizeof(PxVec3); mesh_desc.points.data = points;
                        mesh_desc.triangles.count = 12; mesh_desc.triangles.stride = 3 * sizeof(PxU32); mesh_desc.triangles.data = indices;
                        mesh = PxCreateTriangleMesh(PxCookingParams(params.physics->getTolerancesScale()), mesh_desc, params.physics->getPhysicsInsertionCallback());
                        if (!mesh) throw std::runtime_error("Obstacle mesh cooking failed");
                        shape = params.physics->createShape(PxTriangleMeshGeometry(mesh), *surface, true);
                        mesh->release();
                    }
                    else shape = params.physics->createShape(PxBoxGeometry(p.half), *surface, true);
                    shape->setLocalPose(PxTransform(p.center, PxQuat(p.pitch, PxVec3(1, 0, 0))));
                    actor->attachShape(*shape);
                    shape->release();
                }
                params.scene->addActor(*actor);

                // hold the pedal a driver would keep, stop the clock two seconds after the nose arrives
                const float entry = forward_speed();
                float lowest = entry, worst_step = 0, highest = 0, climb = 0, pitch = 0, after = -1, last = entry;
                const float rest = vehicle.get_body()->getGlobalPose().p.y;
                int contact_steps = 0;
                std::ofstream trace;
                if (!traces.empty())
                {
                    trace.open(traces / ("obstacle_" + std::string(test.name) + "_" + std::to_string(int(kmh)) + ".csv"));
                    trace << "t,nose_m,y,vy,vz,pitch_deg,fl_load,rl_load,fl_y,rl_y,fl_vy,rl_vy\n";
                }
                for (int i = 0; i * dt < 12 && contact_steps * dt < 2; ++i)
                {
                    vehicle.set_throttle(kmh < 20 ? 0.35f : 0.5f);
                    step(vehicle);
                    const PxTransform pose = vehicle.get_body()->getGlobalPose();
                    const float now = forward_speed();
                    if (pose.p.z + origin.offset.z + preset.length * 0.5f > line - 0.3f) ++contact_steps;
                    if (contact_steps)
                    {
                        lowest = PxMin(lowest, now);
                        worst_step = PxMax(worst_step, last - now);
                        highest = PxMax(highest, pose.p.y - rest);
                        climb = PxMax(climb, vehicle.get_body()->getLinearVelocity().y);
                        pitch = PxMax(pitch, fabsf(asinf(PxClamp(pose.q.getBasisVector2().y, -1.0f, 1.0f))));
                        if (after < 0 && contact_steps * dt >= 0.5f) after = now;
                    }
                    last = now;
                    if (trace.is_open() && contact_steps)
                    {
                        const auto& corners = vehicle.get_multibody_state().corners;
                        const auto* front = corners[0].wheel_body;
                        const auto* rear = corners[2].wheel_body;
                        trace << contact_steps * dt << ',' << pose.p.z + origin.offset.z + preset.length * 0.5f - line << ',' << pose.p.y << ',' << vehicle.get_body()->getLinearVelocity().y << ',' << now
                              << ',' << asinf(PxClamp(pose.q.getBasisVector2().y, -1.0f, 1.0f)) * 180 / PxPi << ',' << vehicle.get_wheel_state(0).tire_load << ',' << vehicle.get_wheel_state(2).tire_load
                              << ',' << front->getGlobalPose().p.y << ',' << rear->getGlobalPose().p.y << ',' << front->getLinearVelocity().y << ',' << rear->getLinearVelocity().y << '\n';
                    }
                }
                const float travel = vehicle.get_body()->getGlobalPose().p.z + origin.offset.z + preset.length * 0.5f - line;
                out << id << ',' << test.name << ',' << kmh << ',' << entry * 3.6f << ',' << lowest * 3.6f << ',' << after * 3.6f << ','
                    << forward_speed() * 3.6f << ',' << worst_step * 3.6f << ',' << highest << ',' << climb << ',' << pitch * 180 / PxPi << ',' << travel << '\n';
                params.scene->removeActor(*actor);
                actor->release();
            }
        }
        surface->release();
    }

    // Drops a settled car onto flat ground. Squash is the hub's approach to the road below the free
    // tire radius, so it reads the same whichever contact model carries the load.
    // A flat bed of dry sand that keeps every mark, the engine's terrain field in small.
    struct sand_bed
    {
        static constexpr float cell = 0.0625f;
        static constexpr int size = 4096;
        static inline std::vector<float> depth = std::vector<float>(size * size);
        static float& read(int cx, int cz) { return depth[size_t(cz & (size - 1)) * size + (cx & (size - 1))]; }
        static void clear() { std::fill(depth.begin(), depth.end(), 0.0f); }

        static float at(float x, float z)
        {
            const float gx = x / cell - 0.5f, gz = z / cell - 0.5f;
            const int x0 = int(floorf(gx)), z0 = int(floorf(gz));
            const float tx = gx - x0, tz = gz - z0;
            return (read(x0, z0) * (1 - tx) + read(x0 + 1, z0) * tx) * (1 - tz) + (read(x0, z0 + 1) * (1 - tx) + read(x0 + 1, z0 + 1) * tx) * tz;
        }

        static bool sample(const PxRigidActor*, const PxVec3&, const PxVec3* points, int count, car::soil_sample* samples)
        {
            for (int i = 0; i < count; ++i) samples[i] = {at(points[i].x, points[i].z), 1.21e6f, 1.0f};
            return true;
        }

        static void press(const car::Simulation& vehicle, float dt)
        {
            for (int i = 0; i < car::wheel_count; ++i)
            {
                const car::wheel& w = vehicle.get_wheel_state(i);
                if (!w.grounded) continue;
                const auto* hub = vehicle.get_multibody_state().corners[i].wheel_body;
                const PxVec3 forward = hub->getGlobalPose().q.rotate(PxVec3(1, 0, 0)).cross(PxVec3(0, 1, 0)).getNormalized(), right(forward.z, 0, -forward.x);
                const float radius = vehicle.get_config().wheel_radius_for(i), width = vehicle.get_config().wheel_width_for(i);
                const float travel = hub->getLinearVelocity().dot(forward) * dt, reach = radius + fabsf(travel);
                const PxVec3 at = w.contact_point;
                for (int cz = int(floorf((at.z - reach) / cell)); cz <= int(floorf((at.z + reach) / cell)); ++cz)
                    for (int cx = int(floorf((at.x - reach) / cell)); cx <= int(floorf((at.x + reach) / cell)); ++cx)
                    {
                        const PxVec3 away((cx + 0.5f) * cell - at.x, 0, (cz + 0.5f) * cell - at.z);
                        if (fabsf(away.dot(right)) > width * 0.5f + cell * 0.5f) continue;
                        const float pressed = car::tire_pressed_depth(w.patches, w.row_count, width, away.dot(forward), away.dot(right));
                        if (pressed <= 0) continue;
                        float& value = read(cx, cz);
                        value = PxMax(value, pressed);
                    }
            }
        }
    };

    // Drops on dry sand, then drives over it. The second pass runs in the ruts of the first.
    void sand(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        // the last drop lands on one front wheel
        for (float height : {0.0f, 0.25f, 0.5f, 1.0f, 2.0f, -1.0f})
        {
            const PxQuat tilt = height < 0 ? PxQuat(0.2f, PxVec3(0, 0, 1)) * PxQuat(0.2f, PxVec3(1, 0, 0)) : PxQuat(PxIdentity);
            sand_bed::clear();
            car::Simulation vehicle;
            initialize(vehicle, preset);
            vehicle.soil_resolver = sand_bed::sample;
            const auto& assembly = vehicle.get_multibody_state();
            const auto lift = [&](PxRigidDynamic* actor)
            {
                PxTransform pose = PxTransform(tilt) * actor->getGlobalPose();
                pose.p.y += fabsf(height);
                actor->setGlobalPose(pose);
            };
            lift(vehicle.get_body());
            for (int i = 0; i < assembly.actor_count; ++i)
                if (assembly.actors[i]) lift(assembly.actors[i]);
            float squash = 0, sink = 0, load = 0, twist = 0, moved = 0;
            for (int i = 0; i * dt < 3; ++i)
            {
                step(vehicle);
                sand_bed::press(vehicle, dt);
                const car::wheel& w = vehicle.get_wheel_state(0);
                for (int r = 0; r < w.row_count; ++r) squash = PxMax(squash, w.contacts[r].load > 0 ? w.contacts[r].penetration : 0.0f);
                sink = PxMax(sink, w.soil_sink);
                load = PxMax(load, w.tire_load);
                twist = PxMax(twist, fabsf(vehicle.get_chassis_twist()));
                if (i * dt > 2) moved = PxMax(moved, fabsf(vehicle.get_body()->getLinearVelocity().y));
            }
            out << id << ",drop," << height << ',' << squash * 1000 << ',' << sink * 1000 << ',' << load << ',' << twist * 57.29578f << ',' << moved << ",0,0,0\n";
        }
        sand_bed::clear();
        // pass 0 is hard ground, for the cost of the sand
        for (int pass = 0; pass <= 2; ++pass)
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            if (pass > 0) vehicle.soil_resolver = sand_bed::sample;
            float squash = 0, sink = 0, load = 0, twist = 0, drag = 0;
            std::vector<float> cost;
            int samples = 0;
            for (int i = 0; i * dt < 10; ++i)
            {
                vehicle.set_throttle(i * dt > 1 ? 0.5f : 0.0f);
                const auto start = std::chrono::steady_clock::now();
                step(vehicle);
                if (pass > 0) sand_bed::press(vehicle, dt);
                if (i * dt > 2) cost.push_back(std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - start).count());
                const car::wheel& w = vehicle.get_wheel_state(0);
                twist = PxMax(twist, fabsf(vehicle.get_chassis_twist()));
                if (i * dt < 5) continue;
                ++samples;
                sink += w.soil_sink;
                load += w.tire_load;
                squash += w.contacts[w.row_count / 2].penetration;
                for (int k = 0; k < car::wheel_count; ++k) drag += vehicle.get_wheel_state(k).soil_resistance;
            }
            std::nth_element(cost.begin(), cost.begin() + cost.size() / 2, cost.end());
            out << id << ",drive," << pass << ',' << squash / samples * 1000 << ',' << sink / samples * 1000 << ',' << load / samples << ',' << twist * 57.29578f << ",0,"
                << vehicle.get_body()->getLinearVelocity().magnitude() * 3.6f << ',' << drag / samples << ',' << cost[cost.size() / 2] << '\n';
        }
    }

    // The published law, the patch balance and the frame spring, each against a known answer.
    static void tire_patch_checks()
    {
        const auto fail = [](const char* what) { throw std::runtime_error(std::string("Tire patches: ") + what); };
        const float half_pi = PxPi * 0.5f;
        if (fabsf(car::granular_response(0, half_pi).lift - 1.0f) > 0.01f) fail("a flat plate pushed down is not the reference");
        if (fabsf(car::granular_response(0, half_pi).drag) > 0.01f) fail("a flat plate pushed down drags");
        if (car::granular_response(0.6f, 0.3f).drag <= 0) fail("a raised leading edge meets no resistance");

        car::tire_patch_row row;
        car::soil_sample soil[car::tire_patch_columns];
        for (auto& s : soil) s = {0, 1.2e6f, 1};
        const float radius = 0.4064f, rim = 0.2155f, overlap = 0.12f;
        row.arc = car::tire_patch_arc(radius, overlap);
        car::tire_patch_shape shape;
        shape.prepare(row.arc, 0, 0, 1);
        const auto first = car::solve_soft_row(row, shape, soil, radius, rim, 0.05f, overlap, 90000, 90000, 0.2f);
        float sum = 0;
        for (float value : row.load) sum += value;
        if (fabsf(sum - first.force) > first.force * 0.02f) fail("the patches do not add up to the tire");
        if (!(first.sink > 0.005f && first.deflection > 0.005f) || fabsf(first.sink + first.deflection - overlap) > 0.003f) fail("squash and sink do not fill the overlap");
        const auto again = car::solve_soft_row(row, shape, soil, radius, rim, 0.05f, overlap, 90000, 90000, 0.2f);
        if (fabsf(again.force - first.force) > first.force * 0.02f) fail("a held load keeps sinking");
        const auto lifted = car::solve_soft_row(row, shape, soil, radius, rim, 0.05f, first.sink * 0.9f, 90000, 90000, 0.2f);
        if (lifted.force > 0) fail("the sand sprang back");
        for (auto& s : soil) s = {0, 1e10f, 1};
        const auto firm = car::solve_soft_row(row, shape, soil, radius, rim, 0.05f, 0.04f, 90000, 90000, 0.2f);
        const float expected = car::tire_spring_force(0.04f, 90000, 90000, radius, rim) * 0.2f;
        if (fabsf(firm.force - expected) > expected * 0.02f) fail("rock does not match the hard road law");

        car::chassis_torsion frame;
        for (unsigned i = 0; i < 20 * spartan::physics_step::hz; ++i)
            frame.advance(3000, -3000, 3000, 400, spartan::physics_step::seconds);
        if (fabsf(frame.angle * 57.29578f - 1.0f) > 0.01f) fail("3000 Nm on 3000 Nm per degree is not one degree");
    }

    // With no drive torque at the wheels, only the mounts should carry engine
    // shake to the shell. Exercise idle, a neutral throttle blip and overrun.
    void engine_test(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        car::Simulation vehicle;
        initialize(vehicle, preset);
        vehicle.set_manual_transmission(true);
        vehicle.shift_to_neutral();
        vehicle.set_handbrake(1);
        record(vehicle, "engine_trace.csv");
        const auto& mb = vehicle.get_multibody_state();
        if (!mb.engine_block) throw std::runtime_error("Missing engine block");
        float mass = vehicle.get_body()->getMass();
        for (int i = 0; i < mb.actor_count; ++i) mass += mb.actors[i]->getMass();
        if (fabsf(mass - preset.mass) > 0.1f) throw std::runtime_error("Engine changed assembled vehicle mass");

        const int ticks = static_cast<int>(1.0f / dt + 0.5f);
        float min_idle = PX_MAX_F32, max_idle = 0, peak_rpm = 0, travel = 0, roll = 0, load = 0, peak_pressure = 0;
        double friction_work = 0;
        double rate_sum = 0, sine = 0, cosine = 0, rate_sine = 0, rate_cosine = 0;
        for (int i = 0; i < 3 * ticks; ++i)
        {
            vehicle.set_throttle(i >= ticks && i < ticks + ticks / 3 ? 0.65f : 0.0f);
            step(vehicle);
            const float rpm = vehicle.get_current_engine_rpm();
            if (!std::isfinite(rpm) || !vehicle.get_engine_running() || vehicle.get_current_gear() != 1)
                throw std::runtime_error("Engine failed to run in neutral");
            if (i < ticks)
            {
                min_idle = PxMin(min_idle, rpm);
                max_idle = PxMax(max_idle, rpm);
                // Measure the chassis, after mount isolation. Project its angular
                // velocity onto the firing frequency during settled idle.
                if (i >= ticks / 2)
                {
                    const auto* chassis = vehicle.get_body();
                    const auto axis = chassis->getGlobalPose().q.rotate(vehicle.get_engine_dynamics().axis);
                    const float rate = chassis->getAngularVelocity().dot(axis);
                    const float angle = 0.5f * preset.engine_sound_cylinders * vehicle.get_visual_rotations().combustion_cycle;
                    rate_sum += rate;
                    sine += sinf(angle);
                    cosine += cosf(angle);
                    rate_sine += rate * sinf(angle);
                    rate_cosine += rate * cosf(angle);
                }
            }
            peak_rpm = PxMax(peak_rpm, rpm);
            const auto relative = vehicle.get_body()->getGlobalPose().transformInv(mb.engine_block->getGlobalPose());
            if (!relative.isValid()) throw std::runtime_error("Invalid engine block pose");
            roll = PxMax(roll, fabsf(relative.q.getImaginaryPart().dot(vehicle.get_engine_dynamics().axis)));
            for (auto* mount : mb.engine_mounts)
            {
                if (!mount) throw std::runtime_error("Missing engine mount");
                travel = PxMax(travel, mount->getRelativeTransform().p.magnitude());
                PxVec3 force, moment;
                mount->getConstraint()->getForce(force, moment);
                if (!force.isFinite()) throw std::runtime_error("Invalid mount force");
                load = PxMax(load, force.magnitude());
            }
            peak_pressure = PxMax(peak_pressure, vehicle.get_cylinder_pressure());
            const float torque = vehicle.get_piston_friction_torque();
            if (!(torque >= 0)) throw std::runtime_error("Invalid cylinder friction");
            friction_work += torque * (rpm * PxTwoPi / 60.0f) * dt;
        }
        const int samples = ticks - ticks / 2;
        const double response = (360.0 / PxPi) * std::hypot(rate_sine - sine * rate_sum / samples,
            rate_cosine - cosine * rate_sum / samples) / samples;
        out << id << ',' << mass << ',' << mb.engine_block->getMass() << ',' << min_idle << ',' << max_idle << ','
            << peak_rpm << ',' << peak_pressure << ',' << friction_work << ',' << travel * 1000 << ','
            << 2 * asinf(PxMin(roll, 1.0f)) * 180 / PxPi << ',' << load << ',' << response << std::endl;
        if (!(load > 0 && travel > 0 && travel < 0.05f && peak_rpm > max_idle && std::isfinite(response)))
            throw std::runtime_error("Engine failed mount or throttle response check");
        if (preset.engine_rotary ? (peak_pressure != 0 || friction_work != 0) :
            !(peak_pressure > 0 && (friction_work > 0 || preset.engine_friction == 0)))
            throw std::runtime_error("Incorrect piston contribution");
    }

    void landing(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        for (float height : {0.0f, 0.25f, 0.5f, 1.0f, 2.0f})
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            const auto& assembly = vehicle.get_multibody_state();
            const auto lift = [&](PxRigidDynamic* actor)
            {
                PxTransform pose = actor->getGlobalPose();
                pose.p.y += height;
                actor->setGlobalPose(pose);
            };
            if (height > 0)
            {
                lift(vehicle.get_body());
                for (int i = 0; i < assembly.actor_count; ++i)
                    if (assembly.actors[i]) lift(assembly.actors[i]);
            }

            std::ofstream trace;
            if (!traces.empty())
            {
                trace.open(traces / ("landing_" + std::to_string(int(height * 100)) + "cm.csv"));
                trace << "t,fl_squash_mm,fl_load_n,rl_squash_mm,rl_load_n,body_y,body_vy\n";
            }
            float squash[2] = {}, load[2] = {}, peak_time = 0, rebound = 0;
            const auto start = std::chrono::steady_clock::now();
            int steps = 0;
            for (; steps * dt < 3; ++steps)
            {
                step(vehicle);
                float now[2] = {};
                for (int axle = 0; axle < 2; ++axle)
                {
                    const int wheel = axle * 2;
                    const float hub = assembly.corners[wheel].wheel_body->getGlobalPose().p.y;
                    const float radius = vehicle.get_config().wheel_radius_for(wheel);
                    now[axle] = PxMax(radius - hub, 0.0f);
                    if (now[axle] > squash[axle])
                    {
                        squash[axle] = now[axle];
                        if (axle == 0) peak_time = steps * dt;
                    }
                    load[axle] = PxMax(load[axle], vehicle.get_wheel_state(wheel).tire_load);
                }
                rebound = PxMax(rebound, vehicle.get_body()->getLinearVelocity().y);
                if (trace.is_open())
                    trace << steps * dt << ',' << now[0] * 1000 << ',' << vehicle.get_wheel_state(0).tire_load << ',' << now[1] * 1000 << ','
                          << vehicle.get_wheel_state(2).tire_load << ',' << vehicle.get_body()->getGlobalPose().p.y << ',' << vehicle.get_body()->getLinearVelocity().y << '\n';
            }
            const float wall = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - start).count();
            out << id << ',' << 1 / dt << ',' << height << ',' << squash[0] * 1000 << ',' << squash[1] * 1000 << ',' << load[0] << ',' << load[1] << ','
                << peak_time << ',' << rebound << ',' << wall / steps << ',' << wall / (steps * dt) / 1e4f << '\n';
        }
    }

    // Each level gets a fresh assembly and identical pedal inputs. The lead-in
    // runs without assists so tire temperature and entry speed are comparable.
    void assists(const car::car_preset& preset, const std::string& id, std::ostream& out) const
    {
        // A partial request should stop the opening stroke at the requested
        // position. Exercise the actual input path without engine or tire lag.
        car::Simulation pedal;
        pedal.get_spec() = preset;
        pedal.get_spec().throttle_smoothing = 8;
        pedal.get_spec().brake_smoothing = 4;
        pedal.set_active_gear(0);
        pedal.set_brake(0.7f);
        pedal.set_throttle(0.7f);
        for (int i = 0; i * dt < 0.5f; ++i) pedal.update_input(dt);
        if (pedal.get_throttle() != 0.7f) throw std::runtime_error("Partial pedal failed to settle");
        pedal.set_throttle(0.8f);
        pedal.set_brake(0.8f);
        for (int i = 0; i * dt < 0.06f; ++i)
        {
            pedal.update_input(dt);
            if (pedal.get_throttle() > 0.8f) throw std::runtime_error("Pedal overshoot");
            if (pedal.get_brake() != pedal.get_throttle()) throw std::runtime_error("Reverse pedal response mismatch");
        }
        if (pedal.get_throttle() != 0.8f) throw std::runtime_error("Slow pedal correction");
        pedal.set_throttle(0);
        pedal.set_brake(0);
        pedal.update_input(dt);
        if (pedal.get_throttle() != 0 || pedal.get_brake() != 0) throw std::runtime_error("Delayed pedal release");
        pedal.set_manual_transmission(true);
        pedal.set_brake(1);
        pedal.update_input(dt);
        if (pedal.get_brake() != PxMin(1.0f, 4 * dt)) throw std::runtime_error("Manual reverse lost service brakes");

        // The label for audio and spray must not turn the underlying road
        // into a different material as a wheel crosses the edge of a puddle.
        car::wheel probe;
        auto slide_factor = [&](float depth)
        {
            probe.set_contact_surface(probe.road_surface, depth);
            return car::longitudinal_slide_factor(100.0f / 3.6f, probe.road_surface, probe.water_depth);
        };
        const float dry = slide_factor(0);
        const float thin = slide_factor(0.000199f);
        const float wet = slide_factor(0.000201f);
        if (probe.contact_surface != car::surface_wet_asphalt || !(dry < thin && thin < wet && wet - thin < 0.001f)
            || slide_factor(0) != dry || probe.contact_surface != car::surface_asphalt)
            throw std::runtime_error("Discontinuous asphalt sliding force across water film");

        enum class trial { launch, stop, dirt_stop, split_stop, split_esc, dwell, stick, wheel, toggle_tc, toggle_abs };
        constexpr float period = 1.0f / 0.7f, dwell = 0.5f, end = period + dwell;
        for (auto test : {trial::launch, trial::stop, trial::dirt_stop, trial::split_stop, trial::split_esc, trial::dwell,
                          trial::stick, trial::wheel, trial::toggle_tc, trial::toggle_abs})
        for (int level = 0; level <= 5; ++level)
        {
            const bool toggle = test == trial::toggle_tc || test == trial::toggle_abs;
            if (level != 5 && (toggle || test == trial::wheel)) continue;
            const bool launch = test == trial::launch || test == trial::toggle_tc;
            const bool steering = test == trial::stick || test == trial::wheel;
            const bool turn = test == trial::dwell || steering;
            const bool stop = !launch && !turn;
            const bool dirt = launch || test == trial::dirt_stop || test == trial::toggle_abs;
            const bool split_esc = test == trial::split_esc;
            const bool split = test == trial::split_stop || split_esc;
            const char* name = test == trial::toggle_tc ? "toggle_tc" : test == trial::toggle_abs ? "toggle_abs" :
                               test == trial::stick ? "stick" : test == trial::wheel ? "wheel" :
                               split_esc ? "split_esc" : launch ? "launch" : turn ? "sine_dwell" : "stop";
            car::Simulation vehicle;
            auto soil = [](const PxRigidActor*) { return car::surface_dirt; };
            if (launch) vehicle.surface_resolver = soil;
            if (test == trial::toggle_tc) vehicle.surface_resolver = [](const PxRigidActor*) { return car::surface_ice; };
            initialize(vehicle, preset);
            auto configure = [&](int abs_level, int tc_level, int stability_level, int steering_level)
            {
                vehicle.set_abs_level(abs_level);
                vehicle.set_tc_level(tc_level);
                vehicle.set_stability_level(stability_level);
                vehicle.set_steering_level(steering_level);
                if (vehicle.get_abs_level() != abs_level || vehicle.get_tc_level() != tc_level ||
                    vehicle.get_stability_level() != stability_level || vehicle.get_steering_level() != steering_level)
                    throw std::runtime_error("Assist level readback failed for " + id);
            };
            // All stops and reversals use the same controlled run-up. A
            // high-power car may spin long before reaching the test gate.
            configure(0, launch ? 0 : 3, 0, 0);
            const auto* body = vehicle.get_body();
            float speed = 0;
            const float target = (turn ? 80 : 100) / 3.6f;
            if (!launch)
            {
                for (int i = 0; i * dt < 40 && speed < target + 1; ++i)
                {
                    vehicle.set_throttle(PxMin(1.0f, 0.35f + 0.2f * i * dt));
                    speed = step(vehicle);
                }
                vehicle.set_throttle(0);
                // Approach on asphalt, then coast onto the test surface. Keep
                // the 3 mm water film on the left half of a fixed lane across
                // origin shifts. The engine queries water at local contacts.
                if (dirt) vehicle.surface_resolver = soil;
                if (split)
                {
                    static thread_local const PxVec3* offset;
                    static thread_local PxVec3 right;
                    static thread_local float edge;
                    const auto pose = body->getGlobalPose();
                    offset = &origin.offset;
                    right = pose.q.getBasisVector0();
                    right.y = 0;
                    edge = (pose.p + *offset).dot(right);
                    vehicle.water_resolver = [](const PxVec3& p, car::surface_type road)
                    {
                        if (road != car::surface_asphalt) throw std::runtime_error("Split lane lost its road material");
                        return (p + *offset).dot(right) < edge ? 0.003f : 0.0f;
                    };
                }
                for (int i = 0; i * dt < 10 && speed > target; ++i) speed = step(vehicle);
            }
            const bool reached = launch || fabsf(speed - target) < 0.1f;
            const float entry = speed;
            // Hold ABS at four for the split ESC sweep. Level zero repeats
            // the corresponding split ABS run and serves as a control.
            const int abs_level = split_esc ? 4 : stop ? level : 0, tc_level = launch ? level : 0;
            const int esc_level = test == trial::dwell || split_esc ? level : 0;
            configure(abs_level, tc_level, esc_level, steering ? level : 0);
            if (stop) vehicle.set_brake(1);
            if (launch) vehicle.set_throttle(1);
            float distance = 0, near_lock[car::wheel_count] = {};
            float slip_sum = 0, peak_slip = 0, cut_sum = 0, peak_cut = 0;
            float peak_beta = 0, peak_yaw = 0, residual1 = 0, residual2 = 0;
            int steps = 0, contacts = 0, tc_ticks = 0, abs_ticks = 0, esc_ticks = 0;
            float peak_rack = 0, steering_time = 0, split_time = 0, toggle_time = -1;
            float previous_command = 0;
            bool paused = false;
            const float duration = launch ? 4.0f : turn ? end + 1.75f : 20.0f;
            while (reached && steps * dt < duration && (!stop || speed > 0.1f / 3.6f))
            {
                const float t = steps * dt;
                float command = 0;
                if (turn)
                {
                    // Play the same waveform on the stick and wheel axes.
                    const float phase = t - PxClamp(t - 0.75f * period, 0.0f, dwell);
                    const float angle = t < end ? 270 * sinf(phase * PxTwoPi / period) : 0;
                    command = angle / car::Simulation::handwheel_lock_degrees;
                    vehicle.set_steering(command, test != trial::stick);
                }
                const float last = speed;
                speed = step(vehicle);
                ++steps;
                distance += (last + speed) * 0.5f * dt;
                count_near_lock(vehicle, last, near_lock);
                tc_ticks += vehicle.is_tc_active();
                abs_ticks += vehicle.is_abs_active_any();
                esc_ticks += vehicle.get_assist_state().stability_active;
                const float cut = vehicle.get_tc_reduction();
                if (((!tc_level || paused) && (vehicle.is_tc_active() || cut != 0)) ||
                    ((!abs_level || paused) && vehicle.is_abs_active_any()) || (!esc_level && esc_ticks))
                    throw std::runtime_error("Disabled assist intervened for " + id);
                // Separate trials prevent mid-intervention toggles from
                // contaminating the constant-level launch and stop results.
                if (toggle && toggle_time < 0 && (vehicle.is_tc_active() || vehicle.is_abs_active_any()))
                {
                    configure(0, 0, 0, 0);
                    if (vehicle.is_tc_active() || vehicle.get_tc_reduction() != 0 || vehicle.is_abs_active_any())
                        throw std::runtime_error("Assist retained active state after disabling for " + id);
                    toggle_time = steps * dt;
                    paused = true;
                }
                else if (paused && steps * dt >= toggle_time + 0.2f)
                {
                    configure(abs_level, tc_level, 0, 0);
                    paused = false;
                }
                if (vehicle.is_steering_assist_active())
                {
                    if (test != trial::stick || !level)
                        throw std::runtime_error("Unexpected steering assistance for " + id);
                    steering_time += dt;
                }
                if (turn && test != trial::stick)
                {
                    // Check the actual PhysX drive and the column from the
                    // last completed step, independently of the stick curve.
                    const auto& rack = vehicle.get_multibody_state();
                    if (!rack.rack_joint || !vehicle.is_direct_steering())
                        throw std::runtime_error("Missing direct steering rack for " + id);
                    const float drive = rack.rack_direction * rack.rack_joint->getDrivePosition().p.x / rack.rack_travel;
                    if (!(fabsf(drive - command) < 0.001f &&
                          fabsf(vehicle.get_handwheel_fraction() - previous_command) < 0.001f))
                        throw std::runtime_error("Steering wheel command altered for " + id);
                    previous_command = command;
                }
                peak_rack = PxMax(peak_rack, fabsf(vehicle.get_rack_fraction()));
                if (split && vehicle.get_wheel_state(car::front_left).water_depth > 0 &&
                    vehicle.get_wheel_state(car::front_right).water_depth == 0) split_time += dt;
                cut_sum += cut;
                peak_cut = PxMax(peak_cut, cut);
                for (int i = 0; i < car::wheel_count; ++i)
                {
                    const auto& w = vehicle.get_wheel_state(i);
                    if (!vehicle.is_driven(i) || !w.grounded) continue;
                    const float slip = PxMax(0.0f, w.slip_ratio);
                    slip_sum += slip;
                    peak_slip = PxMax(peak_slip, slip);
                    ++contacts;
                }
                const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
                if (speed > 2) peak_beta = PxMax(peak_beta, fabsf(atan2f(local.x, local.z)));
                const float yaw = fabsf(body->getAngularVelocity().y);
                peak_yaw = PxMax(peak_yaw, yaw);
                if (t < end + 1.0f) residual1 = yaw;
                if (t < end + 1.75f) residual2 = yaw;
            }
            const bool valid = reached && steps && (!stop || speed <= 0.1f / 3.6f) && (!launch || contacts) &&
                               (!split || split_time > 0) && (!toggle || (toggle_time >= 0 && !paused));
            const float fraction = steps ? 1.0f / steps : 0;
            out << id << ',' << (test == trial::toggle_tc ? "ice" : split ? "wet_dry" : dirt ? "dirt" : "asphalt") << ',' << name
                << ',' << level << ',' << valid << ',' << entry * 3.6f << ',' << speed * 3.6f << ',' << steps * dt
                << ',' << (contacts ? slip_sum / contacts : -1) << ',' << peak_slip << ',' << tc_ticks * fraction
                << ',' << cut_sum * fraction << ',' << peak_cut << ',' << distance << ',' << abs_ticks * fraction;
            for (float seconds : near_lock) out << ',' << seconds;
            out << ',' << esc_ticks * dt << ',' << peak_beta * 180 / PxPi << ',' << peak_yaw
                << ',' << (turn && peak_yaw > 0.01f ? residual1 / peak_yaw : -1)
                << ',' << (turn && peak_yaw > 0.01f ? residual2 / peak_yaw : -1)
                << ',' << steering_time << ',' << peak_rack << ',' << split_time << ',' << toggle_time << '\n';
            if (!valid) throw std::runtime_error("Incomplete assist trial " + std::string(name) + " for " + id);
        }
    }

    // Paired direct handwheel inputs at the lower bound of the Euro NCAP
    // terminal amplitude. Preserve the historical road-wheel test below.
    void handwheel_dwell(const car::car_preset& preset) const
    {
        std::ofstream csv(traces / "handwheel_dwell.csv");
        csv.exceptions(std::ios::badbit | std::ios::failbit);
        csv << "direction,time_s,speed_kmh,command_deg,handwheel_deg,yaw_rad_s,lateral_m,yaw_control,matches_preset,active,body_slip_deg\n";
        constexpr float period = 1 / 0.7f;
        constexpr float dwell = 0.5f;
        constexpr float end = period + dwell;
        for (bool control : {false, true})
        for (int sign : {1, -1})
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            vehicle.set_throttle(1);
            float speed = 0;
            for (int i = 0; i * dt < 35 && speed < 81 / 3.6f; ++i) speed = step(vehicle);
            if (speed < 78 / 3.6f) continue;
            const auto* body = vehicle.get_body();
            const auto approach = body->getLinearVelocity();
            const auto right = PxVec3(approach.z, 0, -approach.x).getNormalized();
            float lateral = 0;
            // Supply a straight-line baseline for zeroing and lift before steer.
            const int lead = static_cast<int>(ceilf(1.5f / dt));
            for (int i = -lead; i * dt < end + 2.5f; ++i)
            {
                const float time = i * dt;
                // Keep identical driveline and tire histories up to turn-in.
                if (i == 0) vehicle.get_spec().yaw_control_enabled = control;
                vehicle.set_throttle(time < -0.25f ? PxClamp(0.5f * (81 / 3.6f - speed), 0.0f, 0.5f) : 0);
                const float phase = time - PxClamp(time - 0.75f * period, 0.0f, dwell);
                const float angle = time >= 0 && time < end ? sign * 270 * sinf(phase * PxTwoPi / period) : 0;
                vehicle.set_steering(angle / car::Simulation::handwheel_lock_degrees, true);
                const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
                const float yaw = body->getAngularVelocity().y;
                const float entry = speed;
                const float previous = body->getLinearVelocity().dot(right);
                speed = step(vehicle);
                // Pair state at t with the column drive applied over [t, t+dt).
                // The rack feedback cache still describes the preceding solve.
                const float input = vehicle.get_steering();
                const float drive = copysignf(powf(fabsf(input), preset.steering_linearity), input);
                csv << (sign > 0 ? "right" : "left") << ',' << time << ',' << entry * 3.6f << ',' << angle
                    << ',' << drive * car::Simulation::handwheel_lock_degrees << ',' << yaw << ',' << lateral << ',' << control
                    << ',' << (control == preset.yaw_control_enabled) << ',' << vehicle.get_assist_state().stability_active
                    << ',' << atan2f(local.x, local.z) * 180 / PxPi << '\n';
                lateral += 0.5f * dt * (previous + body->getLinearVelocity().dot(right));
            }
        }
    }

    void reversal(const car::car_preset& preset, std::ostream& out, bool countersteer, std::ostream* recovery = nullptr) const
    {
        // A sine with a dwell at the second peak. Use a common road-wheel
        // request across steering ratios, retaining the rack's physical response.
        car::Simulation vehicle;
        initialize(vehicle, preset);
        vehicle.get_spec().assists.steering_speed_reduction = 0;
        vehicle.set_throttle(1);
        record(vehicle, countersteer ? "countersteer.csv" : "reversal.csv");
        float speed = 0;
        for (int i = 0; i * dt < 35 && speed < 80 / 3.6f; ++i) speed = step(vehicle);
        vehicle.set_throttle(0);
        if (speed < 78 / 3.6f)
        {
            out << ",-1,-1,-1,-1,-1";
            return;
        }
        constexpr float period = 1.0f / 0.7f;
        constexpr float dwell = 0.5f;
        constexpr float end = period + dwell;
        float peak = 0, slip = 0, yaw1 = 0, yaw2 = 0, last = 0;
        const float entry = speed * 3.6f;
        float correction = 0;
        // Keep the historical peak window for comparisons. Single-car
        // traces continue so late recovery or a second spin is visible.
        const float tail = traces.empty() ? 1.76f : 4.0f;
        float heading = 0, settled = 0, tail_slip = 0, tail_yaw = 0;
        const auto forward = [&]() { return vehicle.get_body()->getGlobalPose().q.rotate(PxVec3(0, 0, 1)); };
        auto previous = forward();
        for (int i = 0; i * dt < end + tail; ++i)
        {
            const float t = i * dt;
            const float phase = t - PxClamp(t - 0.75f * period, 0.0f, dwell);
            // The second trace repeats the same disturbance, then a steering-only
            // feedback driver takes over after a 200 ms delay. Never apply a yaw moment.
            const float angle = t >= end ? correction : 0.10f * sinf(phase * PxTwoPi / period);
            const float rack = vehicle.rack_from_road_angle(fabsf(angle));
            const float stick = powf(rack, 1.0f / preset.steering_linearity);
            vehicle.set_steering(angle == 0 ? 0 : copysignf(preset.steering_deadzone + (1 - preset.steering_deadzone) * stick, angle));
            step(vehicle);
            const auto* body = vehicle.get_body();
            const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
            const float yaw = body->getAngularVelocity().y;
            const float beta = atan2f(local.x, local.z);
            const float degrees = fabsf(beta) * 180 / PxPi;
            if (t < end + 1.76f) slip = PxMax(slip, degrees);
            if (recovery)
            {
                const auto current = forward();
                heading += atan2f(previous.z * current.x - previous.x * current.z,
                                  previous.x * current.x + previous.z * current.z);
                previous = current;
                if (t + dt >= end && (degrees > 2 || fabsf(yaw) > 0.05f)) settled = t + dt - end;
                if (t + dt > end + tail - 0.5f)
                {
                    tail_slip = PxMax(tail_slip, degrees);
                    tail_yaw = PxMax(tail_yaw, fabsf(yaw));
                }
            }
            if (countersteer && t >= end + 0.2f)
            {
                const float target = PxClamp(beta - 0.08f * yaw, -0.35f, 0.35f);
                correction += PxClamp(target - correction, -dt, dt);
            }
            if (t >= period * 0.5f && t < end) peak = PxMax(peak, -yaw);
            auto sample = [&](float time, float& value)
            {
                if (t <= time && time < t + dt) value = fabsf(last + (yaw - last) * (time - t) / dt);
            };
            sample(end + 1.0f, yaw1);
            sample(end + 1.75f, yaw2);
            last = yaw;
        }
        if (recovery)
        {
            const auto velocity = vehicle.get_body()->getLinearVelocity();
            const float exit_speed = sqrtf(velocity.x * velocity.x + velocity.z * velocity.z);
            *recovery << (countersteer ? "countersteer" : "neutral") << ',' << entry << ',' << heading * 180 / PxPi
                      << ',' << (settled > tail - 0.5f ? -1 : settled) << ',' << exit_speed * 3.6f
                      << ',' << tail_slip << ',' << tail_yaw << '\n';
        }
        out << ',' << entry << ',' << slip << ',' << peak << ',' << (peak > 0.01f ? yaw1 / peak : -1)
            << ',' << (peak > 0.01f ? yaw2 / peak : -1);
    }
};

int main(int argc, char** argv)
try
{
    const bool use_hulls = argc >= 8 && std::string(argv[argc - 2]) == "--hulls";
    const char* hull_path = use_hulls ? argv[argc - 1] : nullptr;
    if (use_hulls)
    {
        if (std::string(argv[5]) == "-") throw std::runtime_error("Chassis exports require a single car");
        argc -= 2;
    }
    const bool rigid = argc >= 7 && std::string(argv[argc - 1]) == "--rigid"; // obstacles without the contact give
    if (rigid) --argc;
    // Only physical inputs enter the rig. Timings and distance targets stay in the scorer.
    struct test_setup { float mass_kg, front_kpa, rear_kpa; };
    std::map<std::string, test_setup> setups;
    if (argc >= 7 && std::string(argv[argc - 2]) == "--setup")
    {
        std::ifstream input(argv[argc - 1]);
        std::string id;
        test_setup value{};
        while (input >> id)
        {
            if (!(input >> value.mass_kg >> value.front_kpa >> value.rear_kpa) ||
                !(value.mass_kg == 0 || (value.mass_kg >= 200 && value.mass_kg <= 10000)) ||
                !((value.front_kpa == 0 && value.rear_kpa == 0) ||
                  (value.front_kpa >= 50 && value.front_kpa <= 600 && value.rear_kpa >= 50 && value.rear_kpa <= 600)) ||
                !setups.emplace(id, value).second)
                throw std::runtime_error("Invalid or duplicate test setup for " + id);
        }
        if (!input.eof() || setups.empty()) throw std::runtime_error("Missing or empty test setup");
        argc -= 2;
    }
    const bool suspension = argc >= 11 && std::string(argv[argc - 5]) == "--suspension";
    if (suspension) argc -= 5;
    const bool road_load_only = argc >= 6 && std::string(argv[argc - 1]) == "--road-load";
    const bool dirt = argc >= 6 && std::string(argv[argc - 1]) == "--dirt";
    const bool terminal = argc >= 6 && std::string(argv[argc - 1]) == "--speed";
    const bool brakes = argc >= 6 && std::string(argv[argc - 1]) == "--brakes";
    const bool straight = terminal || brakes || dirt || (argc >= 6 && std::string(argv[argc - 1]) == "--straight");
    const bool launch_grid = argc >= 6 && std::string(argv[argc - 1]) == "--launch-grid";
    const bool modulate = argc >= 9 && std::string(argv[argc - 4]) == "--slide";
    const float pedal_swing = modulate ? std::stof(argv[argc - 1]) : 0;
    if (modulate) --argc;
    if (!(pedal_swing >= 0 && pedal_swing <= 0.1f))
        throw std::runtime_error("Expected a pedal amplitude between 0 and 0.1");
    const bool slide_settings = argc >= 8 && std::string(argv[argc - 3]) == "--slide";
    const float turn_in = slide_settings ? std::stof(argv[argc - 2]) : 0.12f;
    const float unwind_gain = slide_settings ? std::stof(argv[argc - 1]) : 1.05f;
    if (!(turn_in > 0 && turn_in < PxHalfPi && unwind_gain >= 0 && std::isfinite(unwind_gain)))
        throw std::runtime_error("Expected a positive turn angle below pi/2 and nonnegative countersteering gain");
    if (slide_settings) argc -= 2;
    const bool slide_grid = argc >= 6 && std::string(argv[argc - 1]) == "--slide-grid";
    const bool slide = slide_grid || (argc >= 6 && std::string(argv[argc - 1]) == "--slide");
    const bool rotation = argc >= 6 && std::string(argv[argc - 1]) == "--rotation";
    const bool assists = argc >= 6 && std::string(argv[argc - 1]) == "--assists";
    const bool obstacles = argc >= 6 && std::string(argv[argc - 1]) == "--obstacles";
    const bool landing = argc >= 6 && std::string(argv[argc - 1]) == "--landing";
    const bool sand = argc >= 6 && std::string(argv[argc - 1]) == "--sand";
    const bool ride = argc >= 6 && std::string(argv[argc - 1]) == "--ride";
    const bool engine_test = argc >= 6 && std::string(argv[argc - 1]) == "--engine";
    const bool subset = road_load_only || launch_grid || straight || slide || rotation || assists || obstacles || landing || sand || ride || engine_test;
    if (subset) --argc;
    const bool replay = !subset && argc == 8 && std::string(argv[6]) == "--replay" && std::string(argv[5]) != "-";
    const bool turn = !subset && argc == 10 && std::string(argv[6]) == "--turn" && std::string(argv[5]) != "-";
    if (!replay && !turn && argc != 5 && argc != 6 && argc != 12)
        throw std::runtime_error("Expected catalogue, output directory, Hz, tire C, [car or - [air C, road C, Pa, wind X Y Z in m/s]] [--road-load | --launch-grid | --straight | --speed | --brakes | --dirt | --slide [TURN_RAD GAIN [PEDAL_SWING]] | --slide-grid | --rotation | --assists | --obstacles [--rigid] | --landing | --sand | --ride | --engine | --turn CSV KMH GEAR [--suspension FRONT_HZ REAR_HZ FRONT_ARB_N_M REAR_ARB_N_M]] [--setup FILE] [--hulls CSV]");
    if (suspension && !turn) throw std::runtime_error("Suspension overrides require a steering trace");
    if (replay && !setups.empty()) throw std::runtime_error("Replay requires the original vehicle setup");
    const bool single = argc > 5 && std::string(argv[5]) != "-";
    car::load_car_directory(argv[1]);
    fs::create_directories(argv[2]);
    PxDefaultAllocator allocator;
    PxDefaultErrorCallback errors;
    auto* foundation = PxCreateFoundation(PX_PHYSICS_VERSION, allocator, errors);
    if (!foundation) throw std::runtime_error("PhysX foundation creation failed");
    PxTolerancesScale scale;
    auto* physics = PxCreatePhysics(PX_PHYSICS_VERSION, *foundation, scale);
    if (!physics || !PxInitExtensions(*physics, nullptr)) throw std::runtime_error("PhysX initialization failed");
    auto* dispatcher = PxDefaultCpuDispatcherCreate(0);
    PxSceneDesc desc(scale);
    spartan::ConfigurePhysicsScene(desc);
    desc.gravity = PxVec3(0, -9.81f, 0);
    desc.cpuDispatcher = dispatcher;
    desc.filterShader = [](PxFilterObjectAttributes, PxFilterData a, PxFilterObjectAttributes, PxFilterData b,
        PxPairFlags& flags, const void*, PxU32) -> PxFilterFlags
    {
        // The production wheel guards overlap the fallback hull by design.
        if (a.word3 && a.word3 == b.word3) return PxFilterFlag::eSUPPRESS;
        flags = PxPairFlag::eCONTACT_DEFAULT | PxPairFlag::eDETECT_CCD_CONTACT | PxPairFlag::eMODIFY_CONTACTS;
        return PxFilterFlag::eDEFAULT;
    };
    car::contact_give_callback contact_give;
    if (!rigid)
    {
        desc.contactModifyCallback = &contact_give;
        desc.ccdContactModifyCallback = &contact_give;
    }
    auto* scene = physics->createScene(desc);
    if (!scene) throw std::runtime_error("PhysX scene creation failed");
    auto* material = physics->createMaterial(0.8f, 0.7f, 0);
    auto* ground = PxCreatePlane(*physics, PxPlane(0, 1, 0, 0), *material);
    scene->addActor(*ground);
    const float hz = std::stof(argv[3]), temperature = std::stof(argv[4]);
    if (!(hz >= 100 && hz <= 1000 && temperature >= -20 && temperature <= 120))
        throw std::runtime_error("Invalid frequency or tire temperature");
    fixture rig{{physics, scene}, 1.0f / hz, temperature};
    if (single && !launch_grid) rig.traces = argv[2];
    validation_chassis chassis;
    if (use_hulls)
    {
        chassis.load(hull_path, argv[5], *physics);
        rig.chassis = &chassis;
    }
    if (argc == 12)
    {
        rig.air = std::stof(argv[6]);
        rig.road = std::stof(argv[7]);
        rig.pressure = std::stof(argv[8]);
        rig.wind = PxVec3(std::stof(argv[9]), std::stof(argv[10]), std::stof(argv[11]));
        if (!(rig.air >= -90 && rig.air <= 60 && rig.road >= -90 && rig.road <= 120 &&
              rig.pressure >= 30000 && rig.pressure <= 120000 && rig.wind.magnitudeSquared() <= 10000))
            throw std::runtime_error("Invalid air or road temperature, pressure or wind");
    }
    std::ofstream output, coast, engine_map;
    if (!turn && !replay && !launch_grid && !straight && !slide && !rotation && !assists && !obstacles && !landing && !sand && !ride && !engine_test && (road_load_only || single))
    {
        coast.exceptions(std::ios::badbit | std::ios::failbit);
        coast.open(fs::path(argv[2]) / "road_load.csv");
        coast << "car,mass_kg,mph,elapsed_s,distance_m,force_n,aero_n,rolling_n,constant_rolling,hz,air_c,road_c,pressure_pa,wind_x,wind_y,wind_z\n";
        engine_map.exceptions(std::ios::badbit | std::ios::failbit);
        engine_map.open(fs::path(argv[2]) / "full_load.csv");
        engine_map << "car,rpm,torque_nm,peak_nm\n";
    }
    if (slide)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / (slide_grid ? "slide_grid.csv" : "slide.csv"));
        output << "car,surface,control,pedal,peak_slip_deg,longest_s,total_s,tc_s,over_60_deg,exit_kmh,exit_slip_deg,turn_rad,unwind_gain,pedal_swing,late_slip_span_deg,late_pedal_mae\n";
    }
    else if (rotation)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "rotation.csv");
        output << "car,surface,test,front_lock_s,rear_lock_s,release_deg,heading_deg,peak_slip_deg,powerslide_s,roll_deg,exit_kmh,"
                  "drivetrain,abs_level,tc_level,stability_level,steering_level\n";
    }
    else if (assists)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "assists.csv");
        output << "car,surface,test,level,valid,entry_kmh,exit_kmh,duration_s,mean_driven_slip,peak_driven_slip,tc_duty,"
                  "mean_tc_cut,peak_tc_cut,distance_m,abs_duty,fl_near_lock_s,fr_near_lock_s,rl_near_lock_s,rr_near_lock_s,"
                  "esc_active_s,peak_slip_deg,peak_yaw_rad_s,residual_1s,residual_1_75s,"
                  "steering_active_s,peak_rack_fraction,split_s,toggle_s\n";
    }
    else if (obstacles)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / (rigid ? "obstacles_rigid.csv" : "obstacles.csv"));
        output << "car,obstacle,target_kmh,entry_kmh,lowest_kmh,after_half_s_kmh,exit_kmh,worst_step_loss_kmh,rise_m,climb_ms,pitch_deg,travel_m\n";
    }
    else if (ride)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "ride.csv");
        output << "car,mass_kg,local_cg_y_m,design_cg_height_m,settled_cg_height_m,front_fraction,settled_front_fraction,assembled_pitch,assembled_yaw,assembled_roll,front_wheel_rate_n_m,rear_wheel_rate_n_m\n";
    }
    else if (engine_test)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "engine.csv");
        output << "car,mass_kg,engine_kg,idle_min_rpm,idle_max_rpm,peak_rpm,peak_gauge_pa,wall_friction_j,peak_mount_mm,peak_roll_deg,peak_mount_n,idle_chassis_firing_deg_s\n";
    }
    else if (landing)
    {
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "landing.csv");
        output << "car,hz,drop_m,front_squash_mm,rear_squash_mm,front_load_n,rear_load_n,front_peak_s,rebound_ms,us_per_step,cpu_percent_of_realtime\n";
    }
    else if (sand)
    {
        rig.tire_patch_checks();
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(fs::path(argv[2]) / "sand.csv");
        output << "car,test,drop_m_or_pass,squash_mm,sink_mm,load_n,twist_deg,settled_mps,speed_kmh,soil_drag_n,us_per_step\n";
    }
    else if (launch_grid)
    {
        output.open(fs::path(argv[2]) / "launch_grid.csv");
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << "car,redline_fraction,target_rpm,release_rpm,hold_s";
        fixture::staged_header(output, true);
        output << '\n';
    }
    else if (brakes)
    {
        output.open(fs::path(argv[2]) / "brakes.csv");
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << "car,mass_kg,hz";
        for (int run = 1; run <= fixture::mean_100kmh.count; ++run) output << ",brake_100kmh_run_" << run << "_m";
        output << ",brake_100kmh_mean_m";
        for (int run = 1; run <= fixture::median_70.count; ++run) output << ",brake_70mph_crossing_" << run << "_m";
        output << ",brake_70mph_median_m\n";
    }
    else if (straight)
    {
        output.open(fs::path(argv[2]) / (terminal ? "speed.csv" : dirt ? "dirt.csv" : "straight.csv"));
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << "car,mass_kg,hz";
        if (dirt) output << ",drivetrain";
        fixture::staged_header(output, false);
        if (terminal)
            output << ",best_5s_kmh,last_5s_kmh,elapsed_s,converged\n";
        else
        {
            const int mph = dirt ? 70 : 60;
            for (int run = 1; run <= (dirt ? 6 : 5); ++run) output << ",brake_" << mph << "mph_run_" << run << "_m";
            output << (dirt ? ",brake_70mph_second_best_m\n" : ",brake_60mph_best_m\n");
        }
    }
    else if (!turn && !replay && !road_load_only)
    {
        output.open(fs::path(argv[2]) / "summary.csv");
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << "car,cold_front_kpa,cold_rear_kpa,mass_kg,settled_front_fraction,assembled_pitch,assembled_roll,net_peak_kw,net_peak_nm,zero_to_60mph_s,zero_to_100_s,brake_70mph_to_0_1_m,brake_100_to_0_1_m,lift_decel_ms2,right_g,left_g,entry_kmh,peak_slip_deg,reversal_yaw_rad_s,residual_1s,residual_1_75s";
        if (single) output << ",catch_entry_kmh,catch_peak_slip_deg,catch_reversal_yaw_rad_s,catch_residual_1s,catch_residual_1_75s";
        for (const char* prefix : {"short", "long", "direct", "recovery", "early"})
            for (const char* metric : {"peak_deg", "opposite_deg", "tail_slip_deg", "tail_yaw_rad_s", "exit_kmh", "backwards"})
                output << ",handbrake_" << prefix << '_' << metric;
        output << ",rolling_5_to_60mph_s";
        fixture::staged_header(output, false);
        output << ",lap_right_g,lap_left_g,passing_30_to_50mph_s,passing_50_to_70mph_s";
        for (const auto mph : {30, 50})
            for (const char* metric : {"gear", "rpm", "lowest_gear", "speed_loss_kmh"})
                output << ",passing_" << mph << '_' << metric;
        output << ",brake_near_lock_fl_s,brake_near_lock_fr_s,brake_near_lock_rl_s,brake_near_lock_rr_s,zero_to_200_s";
        for (int speed = 80; speed <= 200; speed += 20) output << ",curve_brake_" << speed << "_kmh_m";
        for (int run = 1; run <= 6; ++run) output << ",brake_70mph_run_" << run << "_m";
        output << ",brake_70mph_second_best_m,brake_100mph_run_1_m,brake_100mph_run_2_m,brake_100mph_run_3_m,brake_100mph_m";
        for (int g = 2; g < car::max_gears; ++g) output << ",overall_gear_" << g - 1;
        for (int speed = 60; speed <= 220; speed += 20) output << ",fresh_brake_" << speed << "_kmh_m";
        output << ",brake_entry_kmh,crossing_brake_60kmh_m,crossing_brake_120kmh_m";
        for (int run = 1; run <= 5; ++run) output << ",brake_60mph_run_" << run << "_m";
        output << ",brake_60mph_best_m,third_30_to_60kmh_s,sixth_70_to_90kmh_s,sixth_70_to_120kmh_s,sixth_70_to_140kmh_s,contact_law_id";
        output << ",constant_rolling,hz,tire_temperature_c,air_c,road_c,pressure_pa,wind_x,wind_y,wind_z";
        output << '\n';
    }
    int measured = 0;
    for (auto& entry : car::preset_registry)
    {
        const auto id = fs::path(entry.definition->file_path).stem().string();
        if (single && id != argv[5]) continue;
        if (use_hulls && entry.definition->body_is_placeholder)
            throw std::runtime_error("A placeholder body uses preset dimensions. Omit --hulls.");
        fixture::check_patch_width();
        fixture::check_turn_moment();
        fixture::check_column(*entry.instance);
        fixture::check_brush_moment(*entry.instance);
        fixture::check_sliding_direction(*entry.instance);
        fixture::check_brake_heat(*entry.instance);
        fixture::check_tread_heat(*entry.instance);
        fixture::check_tread_wear(*entry.instance);
        fixture::check_contact_geometry();
        fixture::check_rolling_radius();
        fixture::check_differential();
        fixture::check_shaft();
        fixture::check_engine_map(*entry.instance);
        if (replay) rig.replay(*entry.instance, argv[7]);
        else
        {
            auto preset = *entry.instance;
            if (auto it = setups.find(id); it != setups.end())
            {
                const auto& setup = it->second;
                if (setup.mass_kg > 0) preset.mass = setup.mass_kg;
                if (setup.front_kpa > 0)
                {
                    preset.tire_pressure_reference_temp = 20;
                    preset.tire_pressure = setup.front_kpa / 100;
                    preset.rear_tire_pressure = setup.rear_kpa / 100;
                }
            }
            if (coast.is_open())
            {
                rig.coastdown(preset, id, coast);
                // These published curves describe net crank output. A gross
                // torque map would require a separate treatment of losses.
                if (preset.engine_torque_is_net)
                    for (int rpm = 1000; rpm <= preset.engine_redline_rpm; rpm += 250)
                        engine_map << id << ',' << rpm << ',' << car::engine_torque_curve(preset, static_cast<float>(rpm))
                            << ',' << preset.engine_peak_torque << '\n';
            }
            if (suspension)
            {
                preset.front_spring_freq = std::stof(argv[11]);
                preset.rear_spring_freq = std::stof(argv[12]);
                preset.front_arb_stiffness = std::stof(argv[13]);
                preset.rear_arb_stiffness = std::stof(argv[14]);
                if (!(preset.front_spring_freq >= 0.5f && preset.front_spring_freq <= 5 &&
                      preset.rear_spring_freq >= 0.5f && preset.rear_spring_freq <= 5 &&
                      preset.front_arb_stiffness >= 0 && preset.front_arb_stiffness <= 500000 &&
                      preset.rear_arb_stiffness >= 0 && preset.rear_arb_stiffness <= 500000))
                    throw std::runtime_error("Invalid suspension rates");
            }
            if (turn)
                rig.steering_trace(preset, argv[7], std::stof(argv[8]), std::stoi(argv[9]));
            else if (slide)
                rig.slide(preset, id, output, turn_in, unwind_gain, slide_grid, pedal_swing);
            else if (rotation)
            {
                if (single) rig.static_ride(preset);
                rig.rotation(preset, id, output);
            }
            else if (assists)
                rig.assists(preset, id, output);
            else if (obstacles)
                rig.obstacles(preset, id, output);
            else if (ride)
                rig.static_ride(preset, &output, id);
            else if (engine_test)
                rig.engine_test(preset, id, output);
            else if (landing)
                rig.landing(preset, id, output);
            else if (sand)
                rig.sand(preset, id, output);
            else if (brakes)
            {
                output << id << ',' << preset.mass << ',' << hz;
                const float mean = rig.repeated_stops(preset, output, fixture::mean_100kmh);
                output << ',' << mean;
                const float median = rig.repeated_stops(preset, output, fixture::median_70);
                output << ',' << median << '\n';
            }
            else if (straight)
            {
                rig.dirt_straight = dirt;
                for (int mode = 0; mode <= int(dirt && preset.part_time_4wd); ++mode)
                {
                    rig.engage_front = mode != 0;
                    output << id << ',' << preset.mass << ',' << hz;
                    if (dirt)
                    {
                        const int drive = preset.part_time_4wd && !mode ? 0 : preset.drivetrain_type;
                        output << ',' << drive;
                        if (single)
                        {
                            rig.traces = fs::path(argv[2]) / (drive == 2 ? "awd" : drive == 1 ? "fwd" : "rwd");
                            fs::create_directories(rig.traces);
                        }
                    }
                    rig.staged_start(preset, output, 1, 0, false, -1, terminal);
                    if (terminal)
                    {
                        output << '\n';
                        continue;
                    }
                    const float best = rig.repeated_stops(preset, output, dirt ? fixture::second_70 : fixture::best_60);
                    output << ',' << best << '\n';
                }
            }
            else if (launch_grid)
            {
                for (float fraction : {0.0f, 0.55f, 0.30f, 0.42f, 0.65f, 0.75f})
                {
                    output << id << ',' << fraction;
                    rig.staged_start(preset, output, 1, 0, false, fraction);
                    output << '\n';
                }
            }
            else if (!road_load_only)
            {
                output << id;
                rig.measure(preset, output);
            }
        }
        ++measured;
    }
    chassis.meshes.clear();
    ground->release();
    material->release();
    scene->release();
    dispatcher->release();
    PxCloseExtensions();
    physics->release();
    foundation->release();
    return measured ? 0 : 1;
}
catch (const std::exception& error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
