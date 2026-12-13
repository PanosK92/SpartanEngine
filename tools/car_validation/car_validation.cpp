// Standalone fixture for the production vehicle_validate command.
#include "pch.h"
#include "car/CarSimulation.h"
#include "file_system/FileSystem.h"
#include <physx/PxPhysicsAPI.h>
#include "physics/PhysicsSceneConfig.h"
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace physx;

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

struct fixture
{
    car::setup_params params;
    float dt, temperature;
    fs::path traces;

    void record(car::Simulation& vehicle, const char* name) const
    {
        if (traces.empty()) return;
        vehicle.set_log_skeleton(false);
        vehicle.set_telemetry_path((traces / name).string());
        vehicle.set_log_to_file(true);
    }

    void initialize(car::Simulation& vehicle, const car::car_preset& preset) const
    {
        vehicle.get_spec() = preset;
        vehicle.environment_enabled = true;
        if (!vehicle.setup(params) || !vehicle.has_multibody()) throw std::runtime_error("Vehicle assembly failed");
        vehicle.set_parked(false);
        vehicle.set_handbrake(0);
        for (int i = 0; i < 4; ++i)
        {
            auto& tire = vehicle.get_wheel_state(i).thermal;
            tire.core = temperature;
            for (float& zone : tire.surface) zone = temperature;
        }
        for (int i = 0; i < int(1.0f / dt + 0.5f); ++i) step(vehicle);
    }

    float step(car::Simulation& vehicle) const
    {
        vehicle.tick(dt);
        params.scene->simulate(dt);
        params.scene->fetchResults(true);
        const auto& v = vehicle.get_body()->getLinearVelocity();
        if (!v.isFinite()) throw std::runtime_error("Non-finite vehicle velocity");
        return sqrtf(v.x*v.x + v.z*v.z);
    }

    void measure(const car::car_preset& preset, std::ostream& out) const
    {
        constexpr float mph = 0.44704f;
        constexpr float hundred = 100.0f / 3.6f;
        float t60 = -1, t100 = -1, d70 = -1, d100 = -1, coast = -1;
        float kw, rpm, torque, torque_rpm;
        {
            car::Simulation vehicle;
            initialize(vehicle, preset);
            record(vehicle, "straight.csv");
            vehicle.get_peak_output(kw, rpm, torque, torque_rpm);
            vehicle.set_throttle(1);
            float speed = 0;
            for (int i = 0; i * dt < 40 && speed < 130.0f / 3.6f; ++i)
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
            if (speed >= 129.0f / 3.6f)
            {
                const float initial = speed;
                const int steps = int(0.5f / dt + 0.5f);
                for (int i = 0; i < steps; ++i) speed = step(vehicle);
                coast = (initial - speed) / (steps * dt);
            }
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
                crossing(70 * mph, d70);
                crossing(hundred, d100);
                distance += (last + speed) * 0.5f * dt;
            }
            d70 = d70 >= 0 && speed <= 0.1f / 3.6f ? distance - d70 : -1;
            d100 = d100 >= 0 && speed <= 0.1f / 3.6f ? distance - d100 : -1;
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
            for (int i = 0; i * dt < 30 && speed < 15; ++i) speed = step(vehicle);
            const int steps = int(1.0f / dt + 0.5f);
            float steering = 0.1f, pedal = 0.18f;
            constexpr float radius = 45.72f;
            for (int window = 0; window < 16; ++window)
            {
                const PxVec3 start = vehicle.get_body()->getLinearVelocity();
                float distance = 0;
                for (int i = 0; i < steps; ++i)
                {
                    const float target = 15 + 0.65f * (window + i * dt);
                    const float yaw = vehicle.get_body()->getAngularVelocity().y * sign;
                    steering = PxClamp(steering + (speed / radius - yaw) * dt * 0.75f, 0.0f, 0.8f);
                    pedal = PxClamp(pedal + (target - speed) * dt * 0.14f, 0.0f, 1.0f);
                    vehicle.set_steering(sign * steering);
                    vehicle.set_throttle(PxClamp(pedal + (target - speed) * 0.2f, 0.0f, 1.0f));
                    speed = step(vehicle);
                    distance += speed * dt;
                }
                const PxVec3 end = vehicle.get_body()->getLinearVelocity();
                const float delta = sign * atan2f(start.z * end.x - start.x * end.z, start.x * end.x + start.z * end.z);
                if (delta > 0 && fabsf(distance / delta - radius) < radius * 0.05f && window > 1)
                    best = PxMax(best, distance * delta / (9.80665f * PxSqr(steps * dt)));
                if (speed < 10 || steering > 0.65f) break;
            }
            out << ',' << best;
        }
        reversal(preset, out, false);
        if (!traces.empty()) reversal(preset, out, true);
        out << std::endl;
    }

    void reversal(const car::car_preset& preset, std::ostream& out, bool countersteer) const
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
        for (int i = 0; i * dt < end + 1.76f; ++i)
        {
            const float t = i * dt;
            const float phase = t - PxClamp(t - 0.75f * period, 0.0f, dwell);
            // The second trace repeats the same disturbance, then a steering-only
            // feedback driver takes over after a 200 ms delay. Never apply a yaw moment.
            const float angle = t >= end ? correction : 0.10f * sinf(phase * PxTwoPi / period);
            const float rack = PxMin(tanf(fabsf(angle)) / tanf(preset.max_steer_angle), 1.0f);
            const float stick = powf(rack, 1.0f / preset.steering_linearity);
            vehicle.set_steering(angle == 0 ? 0 : copysignf(preset.steering_deadzone + (1 - preset.steering_deadzone) * stick, angle));
            step(vehicle);
            const auto* body = vehicle.get_body();
            const auto local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
            const float yaw = body->getAngularVelocity().y;
            const float beta = atan2f(local.x, local.z);
            slip = PxMax(slip, fabsf(beta) * 180 / PxPi);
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
        out << ',' << entry << ',' << slip << ',' << peak << ',' << (peak > 0.01f ? yaw1 / peak : -1)
            << ',' << (peak > 0.01f ? yaw2 / peak : -1);
    }
};

int main(int argc, char** argv)
try
{
    if (argc < 5 || argc > 6) throw std::runtime_error("Expected catalogue, output directory, Hz and tire temperature");
    car::load_car_directory(argv[1]);
    fs::create_directories(argv[2]);
    std::ofstream output(fs::path(argv[2]) / "summary.csv");
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << "car,net_peak_kw,net_peak_nm,zero_to_60mph_s,zero_to_100_s,brake_70mph_to_0_1_m,brake_100_to_0_1_m,lift_decel_ms2,right_g,left_g,entry_kmh,peak_slip_deg,reversal_yaw_rad_s,residual_1s,residual_1_75s";
    if (argc > 5) output << ",catch_entry_kmh,catch_peak_slip_deg,catch_reversal_yaw_rad_s,catch_residual_1s,catch_residual_1_75s";
    output << '\n';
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
        flags = PxPairFlag::eCONTACT_DEFAULT | PxPairFlag::eDETECT_CCD_CONTACT;
        return PxFilterFlag::eDEFAULT;
    };
    auto* scene = physics->createScene(desc);
    if (!scene) throw std::runtime_error("PhysX scene creation failed");
    auto* material = physics->createMaterial(0.8f, 0.7f, 0);
    auto* ground = PxCreatePlane(*physics, PxPlane(0, 1, 0, 0), *material);
    scene->addActor(*ground);
    const float hz = std::stof(argv[3]), temperature = std::stof(argv[4]);
    if (!(hz >= 100 && hz <= 1000 && temperature >= -20 && temperature <= 120))
        throw std::runtime_error("Invalid frequency or tire temperature");
    fixture rig{{physics, scene}, 1.0f / hz, temperature};
    if (argc > 5) rig.traces = argv[2];
    int measured = 0;
    for (auto& entry : car::preset_registry)
    {
        const auto id = fs::path(entry.definition->file_path).stem().string();
        if (argc > 5 && id != argv[5]) continue;
        output << id;
        rig.measure(*entry.instance, output);
        ++measured;
    }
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
