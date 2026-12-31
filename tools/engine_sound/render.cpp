/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// offline renderer for the procedural engine sound, drives the synthesizer with scripted controls
// derived from a .car file and writes the audio plus the control track the synthesizer saw

#include "../../source/car/car_engine_sound_synthesis.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <map>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    // the game runs the synthesizer at the audio device's rate, --sample_rate renders at another one
    int sample_rate = 48000;
    // one control update per 10 ms, roughly what the game feeds per frame
    int block_size = 480;
    // the hold scenario's operating point, --rpm and --throttle
    float hold_rpm = 0.0f;
    float hold_throttle = 1.0f;

    float clamp01(float v)
    {
        return std::clamp(v, 0.0f, 1.0f);
    }

    float smoothstep(float edge0, float edge1, float x)
    {
        float t = clamp01((x - edge0) / (edge1 - edge0));
        return t * t * (3.0f - 2.0f * t);
    }

    struct car_file
    {
        std::map<std::string, std::string> attributes;

        bool load(const std::string& path)
        {
            std::ifstream file(path);
            if (!file)
            {
                return false;
            }
            std::stringstream text;
            text << file.rdbuf();
            const std::string content = text.str();
            // later attributes override earlier ones, same as the engine's loader
            const std::regex pattern("([A-Za-z_][A-Za-z0-9_]*)=\"([^\"]*)\"");
            for (auto it = std::sregex_iterator(content.begin(), content.end(), pattern); it != std::sregex_iterator(); ++it)
            {
                // the car's name is the first one, on the root node
                if ((*it)[1].str() == "name" && attributes.count("name"))
                {
                    continue;
                }
                attributes[(*it)[1].str()] = (*it)[2].str();
            }
            return true;
        }

        // name=value pairs split by semicolons, what a tuning part would change
        void override_with(const std::string& pairs)
        {
            std::stringstream stream(pairs);
            std::string pair;
            while (std::getline(stream, pair, ';'))
            {
                const size_t split = pair.find('=');
                if (split != std::string::npos)
                {
                    attributes[pair.substr(0, split)] = pair.substr(split + 1);
                }
            }
        }

        float get(const char* name, float fallback) const
        {
            auto it = attributes.find(name);
            return it == attributes.end() ? fallback : std::stof(it->second);
        }

        bool get_bool(const char* name, bool fallback) const
        {
            auto it = attributes.find(name);
            return it == attributes.end() ? fallback : (it->second == "true" || it->second == "1");
        }

        // a named choice, written as its name or as its index, same as the engine's loader
        int get_choice(const char* name, std::initializer_list<const char*> choices, int fallback) const
        {
            auto it = attributes.find(name);
            if (it == attributes.end())
            {
                return fallback;
            }
            int index = 0;
            for (const char* choice : choices)
            {
                if (it->second == choice)
                {
                    return index;
                }
                index++;
            }
            return std::stoi(it->second);
        }

        int get_array(const char* name, float* out, int capacity) const
        {
            auto it = attributes.find(name);
            if (it == attributes.end())
            {
                return 0;
            }
            std::stringstream stream(it->second);
            std::string token;
            int count = 0;
            while (count < capacity && std::getline(stream, token, ','))
            {
                out[count++] = std::stof(token);
            }
            return count;
        }
    };

    struct car_spec
    {
        engine_sound::engine_config config;
        float peak_torque = 300.0f;
        float peak_torque_rpm = 4000.0f;
        float boost_min_rpm = 2500.0f;
        std::vector<float> map_rpm;
        std::vector<float> map_torque;

        // full load torque as a fraction of peak, what the game feeds as load at wide open throttle
        float torque_norm(float rpm) const
        {
            if (map_rpm.size() >= 2)
            {
                if (rpm <= map_rpm.front())
                {
                    return map_torque.front() / peak_torque;
                }
                for (size_t i = 1; i < map_rpm.size(); i++)
                {
                    if (rpm <= map_rpm[i])
                    {
                        float t = (rpm - map_rpm[i - 1]) / std::max(map_rpm[i] - map_rpm[i - 1], 1.0f);
                        return (map_torque[i - 1] + (map_torque[i] - map_torque[i - 1]) * t) / peak_torque;
                    }
                }
                return map_torque.back() / peak_torque;
            }
            const engine_sound::engine_config& c = config;
            if (rpm < peak_torque_rpm)
            {
                return 0.6f + 0.4f * smoothstep(c.idle_rpm, peak_torque_rpm, rpm);
            }
            return 1.0f - 0.15f * clamp01((rpm - peak_torque_rpm) / std::max(c.redline_rpm - peak_torque_rpm, 1.0f));
        }
    };

    struct stage_overrides
    {
        float engine = 0.0f;
        float exhaust = 0.0f;
        float intake = 0.0f;
        float turbo = 0.0f;
        float muffler = -1.0f;
    };

    car_spec make_spec(const car_file& car, const stage_overrides& stages)
    {
        car_spec spec;
        engine_sound::engine_config& c = spec.config;
        c.cylinder_count = static_cast<int>(car.get("engine_sound_cylinders", 4.0f));
        c.bank_count = static_cast<int>(car.get("engine_sound_banks", 1.0f));
        c.bank_angle_deg = car.get("engine_bank_angle_deg", 0.0f);
        c.idle_rpm = car.get("engine_idle_rpm", 800.0f);
        c.redline_rpm = car.get("engine_redline_rpm", 7000.0f);
        c.max_rpm = car.get("engine_max_rpm", c.redline_rpm + 300.0f);
        c.displacement_l = car.get("engine_displacement_l", 2.0f);
        c.bore_mm = car.get("engine_bore_mm", 86.0f);
        c.stroke_mm = car.get("engine_stroke_mm", 86.0f);
        c.compression_ratio = car.get("engine_compression_ratio", 10.0f);
        c.primary_length_m = car.get("exhaust_primary_length_m", 0.45f);
        c.collector_length_m = car.get("exhaust_collector_length_m", 2.0f);
        c.tailpipe_length_m = car.get("exhaust_tailpipe_length_m", 0.6f);
        c.muffler_level = car.get("exhaust_muffler_level", 1.0f);
        c.intake_runner_length_m = car.get("intake_runner_length_m", 0.0f);
        c.intake_valve_duration_deg = car.get("intake_valve_duration_deg", 220.0f);
        c.combustion_variation = car.get("engine_combustion_variation", 0.025f);
        c.header_evenness = car.get("exhaust_header_evenness", 0.1f);
        c.catalyst_density = car.get("exhaust_catalyst_density", 1.0f);
        c.overrun_fuel = car.get("exhaust_overrun_fuel", 0.0f);
        c.wear = car.get("wear", 0.0f);
        c.crank_inertia = car.get("engine_inertia", 0.2f);
        c.turbo_bypass_valve = car.get_bool("turbo_bypass_valve", true);
        c.boost_max_pressure = car.get("boost_max_pressure", 0.0f);
        c.turbo_enabled = car.get_bool("turbo_enabled", false) && c.boost_max_pressure > 0.0f;
        c.boost_wastegate_rpm = car.get("boost_wastegate_rpm", 0.0f);
        c.induction = static_cast<engine_sound::forced_induction>(car.get_choice("forced_induction", { "turbo", "roots", "twin_screw", "centrifugal" }, 0));
        c.turbo_count = static_cast<int>(car.get("turbo_count", 1.0f));
        c.supercharger_drive_ratio = car.get("supercharger_drive_ratio", 2.0f);
        c.supercharger_lobes = static_cast<int>(car.get("supercharger_lobes", 3.0f));
        c.valves_per_cylinder = static_cast<int>(car.get("valves_per_cylinder", 4.0f));
        c.camshafts_per_bank = static_cast<int>(car.get("camshafts_per_bank", 2.0f));
        c.solid_lifters = car.get_bool("solid_lifters", false);
        c.cam_drive_type = static_cast<engine_sound::cam_drive>(car.get_choice("cam_drive", { "chain", "belt", "gear" }, 0));
        c.injection = static_cast<engine_sound::fuel_injection>(car.get_choice("fuel_injection", { "port", "direct", "port_direct", "mechanical" }, 0));
        c.individual_throttle_bodies = car.get_bool("individual_throttle_bodies", false);
        c.air_cooled = car.get_bool("air_cooled", false);
        c.cooling_fan_ratio = car.get("cooling_fan_ratio", 1.6f);
        c.cooling_fan_blades = static_cast<int>(car.get("cooling_fan_blades", 11.0f));
        c.catalytic_converter = car.get_bool("catalytic_converter", true);
        c.particulate_filter = car.get_bool("particulate_filter", false);
        c.crossover = static_cast<engine_sound::exhaust_crossover>(car.get_choice("exhaust_crossover", { "none", "h_pipe", "x_pipe", "merged" }, 0));
        c.exhaust_valve = car.get_bool("exhaust_valve", false);
        c.gearbox = static_cast<engine_sound::gearbox_type>(car.get_choice("gearbox_type", { "manual", "dual_clutch", "automatic", "straight_cut" }, 0));
        c.electric_motor = car.get_bool("electric_enabled", false);
        c.motor_pole_pairs = static_cast<int>(car.get("electric_motor_pole_pairs", 4.0f));

        float values[engine_sound::tuning::max_cylinders] = {};
        int count = car.get_array("engine_firing_order", values, engine_sound::tuning::max_cylinders);
        for (int i = 0; i < count; i++)
        {
            c.firing_order[i] = static_cast<int>(values[i]);
        }
        count = car.get_array("engine_cylinder_bank", values, engine_sound::tuning::max_cylinders);
        for (int i = 0; i < count; i++)
        {
            c.cylinder_bank[i] = static_cast<int>(values[i]);
        }
        std::fill(std::begin(values), std::end(values), 0.0f);
        count = car.get_array("engine_firing_intervals_deg", values, engine_sound::tuning::max_cylinders);
        for (int i = 0; i < count; i++)
        {
            c.firing_intervals_deg[i] = values[i];
        }

        // same muffler opening as the exhaust upgrade in the simulation
        c.engine_stage = stages.engine;
        c.exhaust_stage = stages.exhaust;
        c.intake_stage = stages.intake;
        c.turbo_stage = stages.turbo;
        c.muffler_level *= 1.0f - 0.9f * stages.exhaust;
        if (stages.muffler >= 0.0f)
        {
            c.muffler_level = stages.muffler;
        }

        spec.peak_torque = car.get("engine_peak_torque", 300.0f);
        spec.peak_torque_rpm = car.get("engine_peak_torque_rpm", 4000.0f);
        spec.boost_min_rpm = car.get("boost_min_rpm", 2500.0f);
        float map_rpm[16] = {};
        float map_torque[16] = {};
        int map_count = std::min(car.get_array("engine_map_rpm", map_rpm, 16), car.get_array("engine_map_torque", map_torque, 16));
        spec.map_rpm.assign(map_rpm, map_rpm + map_count);
        spec.map_torque.assign(map_torque, map_torque + map_count);
        return spec;
    }

    struct controls
    {
        float rpm = 0.0f;
        float throttle = 0.0f;
        float load = 0.0f;
        float boost = 0.0f;
        float gearbox_rpm = 0.0f;
        float combustion_nm = 0.0f;
        int gear = 1;
        bool fuel_cut = false;
        bool shifting = false;
        bool overrun = false;
    };

    // a crude engine and driveline, only there to make the controls move the way the game moves them
    struct scenario_state
    {
        float time = 0.0f;
        float rpm = 0.0f;
        float boost = 0.0f;
        float throttle = 0.0f;
        bool cut = false;
        int gear = 1;
        float shift_timer = -1.0f;
    };

    struct scenario
    {
        const char* name;
        float seconds;
        bool starts_engine;
        std::function<void(const car_spec&, scenario_state&, float, controls&)> step;
    };

    // the game's own load mapping, see Car::TickSounds: max(throttle, output torque / peak torque)
    float game_load(float throttle, float torque_norm)
    {
        return clamp01(std::max(throttle, torque_norm));
    }

    // Read up to the optional final JSON field. Quoted vehicle names
    // and surface strings can contain commas and escaped quotes.
    std::vector<std::string> fields(const std::string& line, size_t limit)
    {
        std::vector<std::string> row;
        std::string field;
        bool quoted = false;
        for (size_t i = 0; i < line.size(); ++i)
        {
            const char ch = line[i];
            if (ch == '"' && quoted && i + 1 < line.size() && line[i + 1] == '"')
            {
                field += ch;
                ++i;
            }
            else if (ch == '"') quoted = !quoted;
            else if (!quoted && ch == ',')
            {
                row.push_back(field);
                if (row.size() >= limit) return row;
                field.clear();
            }
            else field += ch;
        }
        row.push_back(field);
        return row;
    }

    struct recorded_block
    {
        controls input;
        int frames;
    };

    std::vector<recorded_block> read_telemetry(const std::string& path, const car_spec& spec)
    {
        std::ifstream file(path);
        std::string line;
        if (!std::getline(file, line)) throw std::runtime_error("Cannot read telemetry header");
        const auto header = fields(line, std::string::npos);
        std::map<std::string, size_t> column;
        for (size_t i = 0; i < header.size() && header[i] != "physics_skeleton_json"; ++i)
            column[header[i]] = i;
        std::vector<recorded_block> result;
        double frames = 0;
        int written = 0;
        while (std::getline(file, line))
        {
            if (line.empty()) continue;
            const auto row = fields(line, column.size());
            auto value = [&](const char* key)
            {
                const auto it = column.find(key);
                if (it == column.end() || it->second >= row.size())
                    throw std::runtime_error(std::string("Missing telemetry field ") + key);
                const float v = std::stof(row[it->second]);
                if (!std::isfinite(v)) throw std::runtime_error(std::string("Non-finite ") + key);
                return v;
            };
            const float dt = value("dt");
            if (dt <= 0 || dt > 1) throw std::runtime_error("Invalid physics timestep");
            frames += dt * sample_rate;
            if (frames > 500000000) throw std::runtime_error("Recording too long for stereo WAV");
            const int end = static_cast<int>(std::round(frames));
            if (end == written) continue;
            controls c;
            c.rpm = value("engine_rpm");
            c.throttle = value(column.count("engine_demand") ? "engine_demand" : "throttle");
            c.combustion_nm = std::max(0.0f, value("engine_output_torque"));
            c.load = game_load(c.throttle, c.combustion_nm / std::max(1.0f, spec.peak_torque));
            c.boost = value("boost_pressure");
            c.fuel_cut = value("rev_limiter") != 0;
            // Telemetry stores the gearbox index (reverse, neutral, first, ...).
            c.gear = static_cast<int>(std::clamp(value("gear"), 0.0f, 32.0f)) - 1;
            c.shifting = value("is_shifting") != 0;
            c.gearbox_rpm = value("gearbox_input_angular_velocity") * (60.0f / 6.2831853f);
            c.overrun = value("engine_running") != 0 && c.throttle < 0.05f &&
                c.rpm > spec.config.idle_rpm + 300 && c.combustion_nm == 0;
            result.push_back({c, end - written});
            written = end;
        }
        if (result.empty()) throw std::runtime_error("Empty telemetry");
        return result;
    }

    void finish_controls(const car_spec& spec, scenario_state& s, float dt, float torque_norm, controls& out)
    {
        const engine_sound::engine_config& c = spec.config;
        float boost_target = 0.0f;
        if (c.turbo_enabled)
        {
            boost_target = c.boost_max_pressure * smoothstep(spec.boost_min_rpm * 0.6f, spec.boost_min_rpm + 800.0f, s.rpm) * s.throttle * s.throttle;
        }
        // spool lag, a turbo takes a few tenths of a second to follow
        float rate = boost_target > s.boost ? 3.0f : 8.0f;
        s.boost += (boost_target - s.boost) * (1.0f - expf(-rate * dt));

        out.rpm = s.rpm;
        out.throttle = s.throttle;
        out.load = game_load(s.throttle, torque_norm);
        // Scripted scenarios only have approximate engine torque. Gameplay
        // supplies the gross crank torque after all interventions.
        out.combustion_nm = s.cut ? 0.0f : std::max(0.0f, torque_norm * spec.peak_torque);
        out.boost = s.boost;
        out.fuel_cut = s.cut;
        out.gear = s.gear;
        out.overrun = s.throttle < 0.05f && s.rpm > c.idle_rpm + 300.0f && torque_norm <= 0.0f;
        out.gearbox_rpm = out.shifting || s.gear == 0 ? 0.0f : s.rpm;
    }

    std::vector<scenario> make_scenarios()
    {
        std::vector<scenario> list;

        list.push_back({ "idle", 6.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            s.rpm = spec.config.idle_rpm;
            s.throttle = 0.0f;
            s.gear = 0;
            finish_controls(spec, s, dt, 0.06f, out);
        } });

        list.push_back({ "start", 5.0f, true, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            s.rpm = spec.config.idle_rpm;
            s.throttle = 0.0f;
            s.gear = 0;
            finish_controls(spec, s, dt, 0.06f, out);
        } });

        // a slow full load sweep, a dyno pull, the reference for order analysis
        list.push_back({ "wot_sweep", 16.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            float t = clamp01((s.time - 1.0f) / 14.0f);
            s.rpm = c.idle_rpm + (c.redline_rpm - c.idle_rpm) * t;
            s.throttle = s.time < 0.8f ? 0.0f : std::min(1.0f, (s.time - 0.8f) / 0.2f);
            s.gear = 3;
            finish_controls(spec, s, dt, s.throttle > 0.0f ? spec.torque_norm(s.rpm) * s.throttle : 0.06f, out);
        } });

        list.push_back({ "part_sweep", 16.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            float t = clamp01((s.time - 1.0f) / 14.0f);
            s.rpm = c.idle_rpm + (c.redline_rpm * 0.75f - c.idle_rpm) * t;
            s.throttle = s.time < 0.8f ? 0.0f : 0.3f;
            s.gear = 3;
            finish_controls(spec, s, dt, s.throttle > 0.0f ? spec.torque_norm(s.rpm) * 0.3f : 0.06f, out);
        } });

        // hold near the top, lift, and let the car drag the engine down in gear
        list.push_back({ "overrun", 8.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            if (s.time < 1.5f)
            {
                s.rpm = c.redline_rpm * 0.9f;
                s.throttle = 1.0f;
            }
            else
            {
                s.throttle = std::max(0.0f, s.throttle - dt / 0.08f);
                float target = c.idle_rpm;
                // engine braking slows a car in gear by a few hundred rpm a second, the engine spends seconds up high
                s.rpm = std::max(target, s.rpm - (120.0f + 0.07f * s.rpm) * dt);
            }
            s.gear = s.rpm > c.idle_rpm + 250.0f ? 3 : 0;
            float torque = s.throttle > 0.05f ? spec.torque_norm(s.rpm) * s.throttle : (s.gear == 0 ? 0.06f : -0.2f);
            finish_controls(spec, s, dt, torque, out);
        } });

        // bouncing off the rev limiter in gear
        list.push_back({ "limiter", 4.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            if (s.time == 0.0f)
            {
                s.rpm = c.redline_rpm * 0.85f;
            }
            s.throttle = 1.0f;
            s.gear = 3;
            if (s.rpm >= c.redline_rpm)
            {
                s.cut = true;
            }
            else if (s.rpm < c.redline_rpm - 200.0f)
            {
                s.cut = false;
            }
            s.rpm += (s.cut ? -2500.0f : 2200.0f) * dt;
            finish_controls(spec, s, dt, s.cut ? -0.1f : spec.torque_norm(s.rpm), out);
        } });

        // a steady operating point, --rpm and --throttle, for looking at one speed without a sweep smearing it
        list.push_back({ "hold", 6.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            s.rpm = hold_rpm > 0.0f ? hold_rpm : c.redline_rpm * 0.9f;
            s.throttle = hold_throttle;
            s.gear = 3;
            finish_controls(spec, s, dt, s.throttle > 0.05f ? spec.torque_norm(s.rpm) * s.throttle : -0.2f, out);
        } });

        // free revving in neutral, short stabs of throttle
        list.push_back({ "blips", 8.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            if (s.time == 0.0f)
            {
                s.rpm = c.idle_rpm;
            }
            float phase = fmodf(s.time, 2.0f);
            float stab = s.time < 1.0f ? 0.0f : (phase > 0.5f && phase < 0.5f + 0.12f + 0.06f * fmodf(s.time / 2.0f, 3.0f) ? 1.0f : 0.0f);
            s.throttle += (stab - s.throttle) * (1.0f - expf(-dt / 0.03f));
            s.gear = 0;
            if (s.throttle > 0.1f)
            {
                s.rpm = std::min(c.redline_rpm, s.rpm + 14000.0f * s.throttle * spec.torque_norm(s.rpm) / std::max(c.crank_inertia * 4.0f, 0.5f) * dt);
            }
            else
            {
                s.rpm = std::max(c.idle_rpm, s.rpm - (1800.0f + 0.5f * s.rpm) * dt);
            }
            float torque = s.throttle > 0.1f ? spec.torque_norm(s.rpm) * s.throttle : (s.rpm > c.idle_rpm + 50.0f ? -0.1f : 0.06f);
            finish_controls(spec, s, dt, torque, out);
        } });

        // a launch through four gears, lifting for each shift
        list.push_back({ "pulls", 14.0f, false, [](const car_spec& spec, scenario_state& s, float dt, controls& out)
        {
            const engine_sound::engine_config& c = spec.config;
            const float rates[4] = { 3600.0f, 2300.0f, 1600.0f, 1100.0f };
            if (s.time == 0.0f)
            {
                s.rpm = c.idle_rpm * 2.5f;
                s.gear = 1;
            }
            out.shifting = false;
            if (s.shift_timer >= 0.0f)
            {
                s.shift_timer += dt;
                out.shifting = true;
                s.throttle = std::max(0.0f, s.throttle - dt / 0.05f);
                // clutch open, the engine drops to the next gear's speed when it closes
                if (s.shift_timer > 0.22f)
                {
                    s.shift_timer = -1.0f;
                    s.rpm *= 0.68f;
                    s.gear = std::min(s.gear + 1, 4);
                }
            }
            else if (s.time > 0.6f)
            {
                s.throttle = std::min(1.0f, s.throttle + dt / 0.08f);
                s.rpm += rates[std::clamp(s.gear - 1, 0, 3)] * spec.torque_norm(s.rpm) * dt;
                if (s.rpm >= c.redline_rpm * 0.97f && s.gear < 4)
                {
                    s.shift_timer = 0.0f;
                }
                s.rpm = std::min(s.rpm, c.redline_rpm);
            }
            float torque = s.throttle > 0.05f ? spec.torque_norm(s.rpm) * s.throttle : -0.1f;
            bool shifting = out.shifting;
            finish_controls(spec, s, dt, torque, out);
            out.shifting = shifting;
            if (shifting)
            {
                out.gearbox_rpm = 0.0f;
            }
        } });

        return list;
    }

    bool write_wav_float(const std::string& path, const std::vector<float>& interleaved)
    {
        FILE* file = nullptr;
        fopen_s(&file, path.c_str(), "wb");
        if (!file)
        {
            return false;
        }
        const std::uint16_t channels = 2;
        const std::uint16_t bits = 32;
        const std::uint16_t format = 3; // ieee float
        const std::uint16_t block_align = channels * 4;
        const std::uint32_t data_bytes = static_cast<std::uint32_t>(interleaved.size() * 4);
        const std::uint32_t riff_size = 36 + data_bytes;
        const std::uint32_t rate = sample_rate;
        const std::uint32_t byte_rate = rate * block_align;
        const std::uint32_t format_size = 16;
        fwrite("RIFF", 1, 4, file);
        fwrite(&riff_size, 4, 1, file);
        fwrite("WAVEfmt ", 1, 8, file);
        fwrite(&format_size, 4, 1, file);
        fwrite(&format, 2, 1, file);
        fwrite(&channels, 2, 1, file);
        fwrite(&rate, 4, 1, file);
        fwrite(&byte_rate, 4, 1, file);
        fwrite(&block_align, 2, 1, file);
        fwrite(&bits, 2, 1, file);
        fwrite("data", 1, 4, file);
        fwrite(&data_bytes, 4, 1, file);
        fwrite(interleaved.data(), 4, interleaved.size(), file);
        fclose(file);
        return true;
    }

    std::string argument(int argc, char** argv, const char* name, const char* fallback)
    {
        const std::string prefix = std::string("--") + name + "=";
        for (int i = 1; i < argc; i++)
        {
            if (strncmp(argv[i], prefix.c_str(), prefix.size()) == 0)
            {
                return argv[i] + prefix.size();
            }
        }
        return fallback;
    }

    engine_sound::listener_view parse_view(const std::string& view)
    {
        if (view == "hood")
        {
            return engine_sound::listener_view::hood;
        }
        if (view == "cabin")
        {
            return engine_sound::listener_view::cabin;
        }
        return engine_sound::listener_view::chase;
    }
}

int main(int argc, char** argv)
{
    const std::string car_path = argument(argc, argv, "car", "");
    const std::string scenario_name = argument(argc, argv, "scenario", "wot_sweep");
    const std::string out_base = argument(argc, argv, "out", "");
    const engine_sound::listener_view view = parse_view(argument(argc, argv, "view", "chase"));
    stage_overrides stages;
    stages.engine = std::stof(argument(argc, argv, "engine_stage", "0"));
    stages.exhaust = std::stof(argument(argc, argv, "exhaust_stage", "0"));
    stages.intake = std::stof(argument(argc, argv, "intake_stage", "0"));
    stages.turbo = std::stof(argument(argc, argv, "turbo_stage", "0"));
    stages.muffler = std::stof(argument(argc, argv, "muffler", "-1"));
    sample_rate = std::clamp(std::stoi(argument(argc, argv, "sample_rate", "48000")), 8000, 192000);
    block_size = sample_rate / 100;
    hold_rpm = std::stof(argument(argc, argv, "rpm", "0"));
    hold_throttle = std::stof(argument(argc, argv, "throttle", "1"));

    std::vector<scenario> scenarios = make_scenarios();
    if (car_path.empty() || out_base.empty())
    {
        printf("usage: engine_sound_render --car=<file.car> --out=<path without extension> [--scenario=name | --telemetry=vehicle.csv] [--view=chase|hood|cabin]\n");
        printf("       [--engine_stage=0..1] [--exhaust_stage=0..1] [--intake_stage=0..1] [--turbo_stage=0..1] [--muffler=0..1]\n");
        printf("       [--set=attribute=value;attribute=value to try a part, e.g. --set=exhaust_header_evenness=0.9]\n");
        printf("       [--sample_rate=48000] [--rpm=.. --throttle=0..1 for the hold scenario]\n");
        printf("scenarios:");
        for (const scenario& s : scenarios)
        {
            printf(" %s", s.name);
        }
        printf("\n");
        return 1;
    }

    car_file car;
    if (!car.load(car_path))
    {
        printf("failed to read %s\n", car_path.c_str());
        return 1;
    }
    car.override_with(argument(argc, argv, "set", ""));
    const car_spec spec = make_spec(car, stages);

    const scenario* chosen = nullptr;
    for (const scenario& s : scenarios)
    {
        if (scenario_name == s.name)
        {
            chosen = &s;
        }
    }
    if (!chosen)
    {
        printf("unknown scenario %s\n", scenario_name.c_str());
        return 1;
    }

    const std::string telemetry = argument(argc, argv, "telemetry", "");
    std::vector<recorded_block> recording;
    scenario replay{"telemetry", 0, false, {}};
    size_t recorded_frames = 0;
    if (!telemetry.empty())
    {
        try
        {
            recording = read_telemetry(telemetry, spec);
        }
        catch (const std::exception& error)
        {
            fprintf(stderr, "%s\n", error.what());
            return 1;
        }
        for (const auto& block : recording) recorded_frames += block.frames;
        replay.seconds = static_cast<float>(recorded_frames) / sample_rate;
        chosen = &replay;
    }

    engine_sound::synthesizer synth;
    synth.initialize(sample_rate);
    synth.configure(spec.config);

    scenario_state state;
    controls first;
    if (recording.empty()) chosen->step(spec, state, 0.0f, first);
    else first = recording.front().input;
    synth.set_parameters(first.rpm, first.throttle, first.load, first.boost, first.fuel_cut, first.gear, first.shifting, view, first.gearbox_rpm, first.overrun, 1.0f, first.combustion_nm);
    if (chosen->starts_engine)
    {
        synth.start();
    }
    else
    {
        synth.prime();
    }

    // exercises the synthesizer's own capture path, the one the engine_sound_capture mcp tool uses
    const bool dump = argument(argc, argv, "dump", "0") == "1";
    if (dump && !synth.begin_dump(chosen->seconds - 0.05f))
    {
        printf("begin_dump failed\n");
        return 1;
    }

    const int blocks = recording.empty() ? static_cast<int>(chosen->seconds * sample_rate / block_size) : static_cast<int>(recording.size());
    const float dt = static_cast<float>(block_size) / sample_rate;
    size_t offset = 0;
    std::vector<float> audio((recording.empty() ? static_cast<size_t>(blocks) * block_size : recorded_frames) * 2);
    std::string csv = "time,rpm,rpm_heard,throttle,load,boost,fuel_cut,overrun,shifting,gear,output_rms,output_peak,limiter_gain,pops_fired,exhaust_rms,intake_rms,turbo_rms,mechanical_rms,combustion_nm,power_strokes,burning_strokes,exhaust_openings,last_opening_pressure_bar\n";

    std::uint64_t last_burns = 0;
    for (int b = 0; b < blocks; b++)
    {
        controls c;
        const int count = recording.empty() ? block_size : recording[b].frames;
        if (!recording.empty()) c = recording[b].input;
        else if (b > 0)
        {
            chosen->step(spec, state, dt, c);
        }
        else
        {
            c = first;
        }
        synth.set_parameters(c.rpm, c.throttle, c.load, c.boost, c.fuel_cut, c.gear, c.shifting, view, c.gearbox_rpm, c.overrun, 1.0f, c.combustion_nm);
        // the motor sits behind the gearbox, a mid gear's ratio is close enough for a scripted run
        synth.set_electric(c.gearbox_rpm / 1.6f, c.throttle * 0.8f);
        synth.generate(audio.data() + offset * 2, count, true);
        const float time = static_cast<float>(offset) / sample_rate;
        offset += count;
        state.time += dt;

        const engine_sound::debug_data debug = synth.get_debug();
        // A valve may still open on a charge fired before the cut.
        // New power strokes must not burn until the ECU restores fuel.
        if ((c.fuel_cut || c.combustion_nm == 0) && debug.burning_strokes != last_burns)
        {
            fprintf(stderr, "Unexpected combustion at %.4f s\n", time);
            return 1;
        }
        last_burns = debug.burning_strokes;
        char row[384];
        snprintf(row, sizeof(row), "%.4f,%.1f,%.1f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%.5f,%.5f,%.4f,%d,%.5f,%.5f,%.5f,%.5f,%.4f,%llu,%llu,%llu,%.5f\n",
            time, c.rpm, debug.rpm, c.throttle, c.load, c.boost, c.fuel_cut ? 1 : 0, c.overrun ? 1 : 0, c.shifting ? 1 : 0, c.gear,
            debug.output_level, debug.output_peak, debug.limiter_gain, debug.pops_fired,
            debug.exhaust_level, debug.intake_level, debug.turbo_level, debug.mechanical_level, c.combustion_nm,
            static_cast<unsigned long long>(debug.power_strokes), static_cast<unsigned long long>(debug.burning_strokes),
            static_cast<unsigned long long>(debug.exhaust_openings), debug.last_opening_pressure_bar);
        csv += row;
    }

    if (!write_wav_float(out_base + ".wav", audio))
    {
        printf("failed to write %s.wav\n", out_base.c_str());
        return 1;
    }
    std::ofstream(out_base + ".csv") << csv;
    if (dump && (!synth.dump_ready() || !synth.save_dump((out_base + "_dump.wav").c_str())))
    {
        printf("dump was not saved\n");
        return 1;
    }

    const engine_sound::engine_config& c = spec.config;
    std::ostringstream meta;
    meta << "{\"car\":\"" << car.attributes["name"] << "\",\"scenario\":\"" << chosen->name << "\",\"sample_rate\":" << sample_rate
         << ",\"cylinders\":" << c.cylinder_count << ",\"banks\":" << c.bank_count << ",\"idle_rpm\":" << c.idle_rpm
         << ",\"redline_rpm\":" << c.redline_rpm << ",\"muffler_level\":" << c.muffler_level << ",\"turbo\":" << (c.turbo_enabled ? "true" : "false") << "}\n";
    std::ofstream(out_base + ".json") << meta.str();
    if (dump)
    {
        std::ofstream(out_base + "_dump.json") << meta.str();
    }
    printf("wrote %s.wav (%s, %.1f s)\n", out_base.c_str(), chosen->name, chosen->seconds);
    return 0;
}
