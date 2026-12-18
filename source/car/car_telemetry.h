/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/
#pragma once

#include "imgui/source/imgui.h"
#include "../ui/imgui.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cfloat>
#include <string>
#include <vector>

// Presentation only: a snapshot keeps drawing independent of the vehicle. Units are SI unless named.
// Every panel draws in its own local design space (origin top left) so the hud can place panels freely.
namespace spartan::car_hud::telemetry
{
    inline constexpr float psi_per_bar = 14.503774f;
    struct vehicle_options
    {
        std::vector<std::string> names;
        int selected = -1;
        bool full_simulation = true, collision = false;
        int visualization = 0;
    };
    struct corner
    {
        bool grounded = false, abs = false;
        float surface[3] = {}, core = 0, pressure = 0, wear = 0, damage = 0;
        float load = 0, saturation = 0, compression = 0, slip_ratio = 0, slip_angle = 0;
        float brake_temp = 0, brake_efficiency = 1;
        std::string road = "--";
        float surface_grip = 0, surface_rolling = 0;
        bool mixed_surface = false;
    };

    struct snapshot
    {
        uint64_t vehicle_id = 0;
        std::string name, gear, differential;
        float speed = 0, rpm = 0, redline = 1, boost = 0, boost_max = 1;
        float throttle = 0, brake = 0, steering = 0, handbrake = 0;
        float lateral_g = 0, longitudinal_g = 0, torque = 0, motor_kw = 0, clutch = 0;
        float battery_soc = 0, battery_temp = 0, battery_kw = 0, battery_hot = 55;
        float drag = 0, front_downforce = 0, rear_downforce = 0, ride_height = 0;
        float optimal_temp = 80, temp_range = 30, tc_reduction = 0;
        double distance = 0;
        int abs_level = 0, tc_level = 0, stability_level = 0, steering_level = 0;
        bool abs_active = false, tc_active = false, stability_active = false, steering_active = false;
        bool automatic = false;
        bool drs_enabled = false, drs_active = false, turbo = false, hybrid = false;
        bool shifting = false, limiter = false, engine_running = false, aero_valid = false;
        bool full_simulation = true;
        std::array<corner, 4> wheels;
    };

    struct sample
    {
        double time = 0;
        float speed = 0, throttle = 0, brake = 0, lateral_g = 0, longitudinal_g = 0;
        std::array<float, 4> travel = {};
    };

    struct history
    {
        static constexpr int capacity = 241;
        static constexpr double duration = 8.0;
        std::array<sample, capacity> samples = {};
        int count = 0, next = 0;
        uint64_t vehicle_id = 0;
        std::string car_name;
        bool full_simulation = true;
        double last_seen = -1, last_distance = 0;

        const sample& at(int i) const { return samples[(next - count + capacity + i) % capacity]; }

        void update(const snapshot& s, double now)
        {
            // Never join traces across hidden huds, car switches or resets.
            if (vehicle_id != s.vehicle_id || car_name != s.name || full_simulation != s.full_simulation ||
                now - last_seen > 0.5 || now < last_seen || s.distance < last_distance)
            {
                count = next = 0;
                vehicle_id = s.vehicle_id;
                car_name = s.name;
                full_simulation = s.full_simulation;
            }
            last_seen = now;
            last_distance = s.distance;
            if (count && now - at(count - 1).time < 1.0 / 30.0)
                return;
            sample& p = samples[next];
            p = {now, s.speed, s.throttle, s.brake, s.lateral_g, s.longitudinal_g, {}};
            for (int i = 0; i < 4; ++i)
                p.travel[i] = s.wheels[i].compression;
            next = (next + 1) % capacity;
            count = std::min(count + 1, capacity);
        }
    };

    inline constexpr ImU32 ink = IM_COL32(234, 241, 246, 255);
    inline constexpr ImU32 muted = IM_COL32(151, 170, 186, 255);
    inline constexpr ImU32 cyan = IM_COL32(83, 216, 229, 255);
    inline constexpr ImU32 green = IM_COL32(126, 223, 163, 255);
    inline constexpr ImU32 amber = IM_COL32(255, 194, 106, 255);
    inline constexpr ImU32 red = IM_COL32(255, 111, 115, 255);
    inline constexpr ImU32 blue = IM_COL32(120, 169, 255, 255);
    inline constexpr ImU32 track = IM_COL32(43, 58, 72, 255);
    inline constexpr ImU32 wheel_colors[4] = {cyan, amber, blue, IM_COL32(206, 159, 244, 255)};

    // hud panel sizes in design units
    inline constexpr float corner_w = 244, corner_h = 210;
    inline constexpr float g_force_w = 268, g_force_h = 225;
    inline constexpr float powertrain_w = 304, powertrain_h = 225;
    inline constexpr float aero_w = 304, aero_h = 153;
    inline constexpr float history_h = 106;
    inline constexpr float inputs_w = 268, inputs_h = 153;
    inline constexpr float chassis_w = 304, chassis_h = 230;

    inline float unit(float x) { return std::isfinite(x) ? std::clamp(x, 0.0f, 1.0f) : 0.0f; }

    // Uniform scaling preserves circular instruments. at() re-bases a painter on a panel's top left.
    struct painter
    {
        ImDrawList* dl;
        ImVec2 origin;
        float scale;
        ImU32 fill = IM_COL32(20, 31, 43, 250);

        painter at(float x, float y) const { return {dl, point(x, y), scale, fill}; }
        ImVec2 point(float x, float y) const { return {origin.x + x * scale, origin.y + y * scale}; }
        void rect(float x, float y, float w, float h, ImU32 color, float radius = 4) const
        {
            dl->AddRectFilled(point(x, y), point(x + w, y + h), color, radius * scale);
        }
        void line(float x, float y, float ex, float ey, ImU32 color, float width = 1) const
        {
            dl->AddLine(point(x, y), point(ex, ey), color, width * scale);
        }
        void text(float x, float y, float size, ImU32 color, const char* value) const
        {
            dl->AddText(ImGui::GetFont(), size * scale, point(x, y), color, value);
        }
        template<typename... Args>
        void label(float x, float y, float size, ImU32 color, const char* format, Args... args) const
        {
            char buffer[160];
            std::snprintf(buffer, sizeof(buffer), format, args...);
            text(x, y, size, color, buffer);
        }
        void right(float x, float y, float size, ImU32 color, const char* value) const
        {
            const float width = ImGui::GetFont()->CalcTextSizeA(size * scale, FLT_MAX, 0, value).x / scale;
            text(x - width, y, size, color, value);
        }
        void card(float x, float y, float w, float h, const char* title, const char* note = "") const
        {
            // soft drop shadow lifts the card off the 3d scene behind it
            dl->AddRectFilled(point(x + 2, y + 4), point(x + w + 2, y + h + 4), IM_COL32(0, 0, 0, 70), 9 * scale);
            gui::glass_pane(point(x, y), point(x + w, y + h), 9 * scale);
            rect(x, y, w, h, fill, 9);
            dl->AddRect(point(x, y), point(x + w, y + h), IM_COL32(53, 73, 90, 180), 9 * scale);
            text(x + 16, y + 13, 13, muted, title);
            right(x + w - 16, y + 13, 12, muted, note);
        }
        void bar(float x, float y, float w, float h, float value, ImU32 color) const
        {
            rect(x, y, w, h, track, h / 2);
            if (unit(value) > 0)
                rect(x, y, w * unit(value), h, color, h / 2);
        }
    };

    inline void draw_dashboard(const painter& p, float width, const snapshot& s)
    {
        p.dl->PushClipRect(p.point(0, 0), p.point(width - 60, 20), true);
        p.text(0, 0, 14, muted, s.name.c_str());
        p.dl->PopClipRect();
        bool fade = false, damage = false;
        for (const auto& w : s.wheels)
        {
            fade |= w.brake_efficiency < 0.8f;
            damage |= w.damage > 0.1f || w.wear > 0.7f;
        }
        if (s.full_simulation)
        {
            if (fade) p.right(width, 0, 13, red, "FADE");
            else if (damage) p.right(width, 0, 13, amber, "TIRES");
            else p.right(width, 0, 13, green, "FULL");
        }
        else p.right(width, 0, 13, muted, "TRAFFIC");
        p.label(0, 20, 27, ink, "%.0f", s.speed);
        p.text(55, 31, 13, muted, "km/h");
        p.text(108, 20, 26, s.shifting ? amber : cyan, s.gear.c_str());
        if (!s.full_simulation) return;
        char rpm[48];
        std::snprintf(rpm, sizeof(rpm), "%.0f RPM", s.rpm);
        p.right(width, 25, 20, s.limiter ? red : ink, rpm);
        const float fraction = unit(s.rpm / std::max(s.redline, 1.0f));
        for (int i = 0; i < 32; ++i)
            p.rect(i * width / 32, 55, width / 32 - 2, 5, fraction * 32 > i ? (i >= 29 ? red : i >= 26 ? amber : cyan) : track, 1);
    }

    // throttle, brake, handbrake and steering, inputs_w x inputs_h
    inline void draw_inputs(const painter& p, const snapshot& s)
    {
        p.card(0, 0, inputs_w, inputs_h, "DRIVER INPUTS");
        const auto input = [&](float y, const char* name, float value, ImU32 color)
        {
            p.text(16, y, 12, muted, name);
            p.bar(100, y + 4, 99, 6, value, color);
            p.label(215, y - 1, 13, ink, "%.0f", value * 100);
        };
        input(40, "THROTTLE", s.throttle, cyan);
        input(65, "BRAKE", s.brake, red);
        input(90, "HANDBRAKE", s.handbrake, amber);
        p.text(16, 124, 12, muted, "STEERING");
        p.line(100, 130, 199, 130, track, 4);
        p.line(149, 123, 149, 137, muted);
        p.dl->AddCircleFilled(p.point(100 + unit(s.steering * 0.5f + 0.5f) * 99, 130), 4 * p.scale, cyan);
        p.label(210, 123, 12, ink, "%+.0f", s.steering * 100);
    }

    // schematic top view with grounded wheels and the front/rear load split, chassis_w x chassis_h
    inline void draw_chassis(const painter& p, const snapshot& s)
    {
        p.card(0, 0, chassis_w, chassis_h, "CHASSIS", "TOP VIEW");
        p.text(49, 38, 11, muted, "FRONT");
        p.rect(40, 56, 54, 146, IM_COL32(25, 42, 55, 255), 19);
        p.dl->AddRect(p.point(40, 56), p.point(94, 202), IM_COL32(71, 102, 124, 255), 19 * p.scale);
        p.rect(46, 80, 42, 32, IM_COL32(48, 74, 92, 255), 7);
        p.rect(46, 158, 42, 20, IM_COL32(48, 74, 92, 255), 5);
        for (int i = 0; i < 4; ++i)
        {
            const float x = i % 2 ? 95.0f : 28.0f, y = i < 2 ? 70.0f : 160.0f;
            p.rect(x, y, 11, 27, s.wheels[i].grounded ? wheel_colors[i] : track, 3);
            p.line(i % 2 ? 109.0f : 25.0f, y + 13, i % 2 ? 120.0f : 14.0f, y + 13, track);
        }
        p.text(51, 208, 11, muted, "REAR");
        const float front_load = s.wheels[0].load + s.wheels[1].load;
        const float rear_load = s.wheels[2].load + s.wheels[3].load;
        p.text(150, 60, 11, muted, "LOAD F/R");
        if (front_load + rear_load > 1)
        {
            const float front = front_load / (front_load + rear_load);
            p.label(150, 80, 17, ink, "%.0f / %.0f", front * 100, (1 - front) * 100);
            p.bar(150, 108, 134, 5, front, cyan);
        }
        else
            p.text(150, 84, 12, amber, "UNLOADED");
        const char* names[] = {"FL", "FR", "RL", "RR"};
        for (int i = 0; i < 4; ++i)
        {
            const float y = 128 + i * 18.0f;
            p.rect(150, y + 5, 10, 3, wheel_colors[i], 1);
            p.label(166, y, 11, s.wheels[i].grounded ? ink : amber, "%s  %.2f kN%s", names[i], s.wheels[i].load * 0.001f, s.wheels[i].grounded ? "" : "  AIR");
        }
    }

    inline ImU32 heat(float temperature, const snapshot& s)
    {
        const float band = std::max(s.temp_range * 0.5f, 5.0f);
        return temperature < s.optimal_temp - band ? blue :
            temperature > s.optimal_temp + band ? amber : green;
    }

    inline void draw_corner(const painter& p, float x, float y, int i, const snapshot& s)
    {
        const corner& w = s.wheels[i];
        const char* names[] = {"FRONT LEFT", "FRONT RIGHT", "REAR LEFT", "REAR RIGHT"};
        const char* state = !w.grounded ? "AIR" : w.abs ? "ABS" : w.saturation >= 0.95f ? "SLIDE" : "CONTACT";
        const ImU32 status = !w.grounded || w.saturation >= 0.95f ? amber : w.abs ? cyan : green;
        p.card(x, y, corner_w, corner_h, names[i]);
        p.rect(x, y + 14, 3, 14, wheel_colors[i], 1);
        p.right(x + 230, y + 14, 12, status, state);
        // Inside / centre / outside are separate measured tread temperatures.
        const char* zones[] = {"I", "C", "O"};
        for (int z = 0; z < 3; ++z)
        {
            const float zx = x + 15 + z * 29.0f;
            p.rect(zx, y + 39, 25, 42, IM_COL32(33, 47, 61, 255), 4);
            p.rect(zx, y + 39, 25, 4, heat(w.surface[z], s), 2);
            p.text(zx + 9, y + 46, 10, muted, zones[z]);
            p.label(zx + 3, y + 61, 13, heat(w.surface[z], s), "%.0f", w.surface[z]);
        }
        p.label(x + 112, y + 37, 25, ink, "%.0f C", w.core);
        p.label(x + 113, y + 66, 12, muted, "%.1f PSI", w.pressure * psi_per_bar);
        p.label(x + 15, y + 89, 12, muted, "WEAR %.0f%%", w.wear * 100);
        p.bar(x + 89, y + 93, 37, 4, w.wear, w.wear > 0.7f ? red : amber);
        p.label(x + 139, y + 89, 12, w.brake_efficiency < 0.8f ? red : ink, "BRK %.0f C", w.brake_temp);
        p.label(x + 15, y + 110, 12, ink, "%.2f kN", w.load * 0.001f);
        p.label(x + 112, y + 110, 12, status, "GRIP USED %.0f%%", w.saturation * 100);
        p.bar(x + 15, y + 130, 211, 5, w.saturation, status);
        p.label(x + 15, y + 141, 11, muted, "SLIP %+.0f%% / %+.1f deg", w.slip_ratio * 100, w.slip_angle);
        p.right(x + 229, y + 141, 10, muted, ("TRAVEL " + std::to_string(static_cast<int>(w.compression * 100)) + "%").c_str());
        p.label(x + 15, y + 157, 11, w.surface_grip < 0.8f ? amber : ink, "%s%s",
            w.grounded ? w.road.c_str() : "NO CONTACT", w.grounded && w.mixed_surface ? " / MIXED" : "");
        if (w.grounded)
            p.label(x + 15, y + 173, 10, muted, "SURFACE GRIP %.0f%%   ROLL x%.1f", w.surface_grip * 100, w.surface_rolling);
        p.label(x + 15, y + 189, 11, w.damage > 0.1f ? red : muted, "DAMAGE %.0f%%", w.damage * 100);
        p.label(x + 112, y + 189, 11, w.brake_efficiency < 0.8f ? red : muted, "BRAKE EFF. %.0f%%", w.brake_efficiency * 100);
    }

    template<typename Value>
    inline void trace(const painter& p, const history& h, double now, float x, float y, float w, float height,
        float maximum, ImU32 color, Value value)
    {
        bool previous_valid = false;
        ImVec2 previous;
        for (int i = 0; i < h.count; ++i)
        {
            const sample& s = h.at(i);
            const double age = now - s.time;
            if (age > history::duration || age < 0)
                continue;
            ImVec2 point = p.point(x + w * static_cast<float>(1.0 - age / history::duration),
                y + height * (1 - unit(value(s) / maximum)));
            if (previous_valid)
                p.dl->AddLine(previous, point, color, 1.4f * p.scale);
            previous = point;
            previous_valid = true;
        }
    }

    // friction circle with a two second trail, g_force_w x g_force_h
    inline void draw_g_force(const painter& p, const snapshot& s, const history& h, double now)
    {
        p.card(0, 0, g_force_w, g_force_h, "G-FORCE", "2 g RANGE");
        const float cx = 134, cy = 110, radius = 67;
        for (int r = 1; r <= 2; ++r)
            p.dl->AddCircle(p.point(cx, cy), radius * r * 0.5f * p.scale, track, 64);
        p.line(cx - radius, cy, cx + radius, cy, track);
        p.line(cx, cy - radius, cx, cy + radius, track);
        p.text(111, 33, 10, muted, "ACCEL");
        p.text(113, 182, 10, muted, "BRAKE");
        p.text(47, 105, 11, muted, "L");
        p.text(215, 105, 11, muted, "R");
        const auto g_point = [&](float lat, float lon)
        {
            const float length = std::sqrt(lat * lat + lon * lon);
            const float factor = radius / std::max(2.0f, length);
            return p.point(cx + lat * factor, cy - lon * factor);
        };
        for (int i = 0; i < h.count; ++i)
        {
            const sample& v = h.at(i);
            const double age = now - v.time;
            if (age > 2.0 || age < 0)
                continue;
            p.dl->AddCircleFilled(g_point(v.lateral_g, v.longitudinal_g), 2 * p.scale,
                IM_COL32(83, 216, 229, static_cast<int>(150 * (1 - age / 2.0))));
        }
        p.dl->AddCircleFilled(g_point(s.lateral_g, s.longitudinal_g), 5 * p.scale, cyan);
        p.label(16, 202, 13, ink, "LAT %+.2f", s.lateral_g);
        p.label(147, 202, 13, ink, "LONG %+.2f", s.longitudinal_g);
    }

    // engine, motor, clutch and battery, powertrain_w x powertrain_h
    inline void draw_powertrain(const painter& p, const snapshot& s)
    {
        p.card(0, 0, powertrain_w, powertrain_h, "POWERTRAIN", s.engine_running ? "RUNNING" : "ENGINE OFF");
        p.label(16, 38, 30, ink, "%.0f", s.torque);
        p.text(16, 74, 12, muted, "ENGINE / Nm");
        p.label(173, 38, 30, cyan, "%.0f", s.motor_kw);
        p.text(173, 74, 12, muted, "MOTOR / kW");
        p.line(16, 101, 288, 101, track);
        p.text(16, 114, 12, muted, "CLUTCH");
        p.bar(88, 119, 80, 5, s.clutch, cyan);
        p.label(184, 114, 12, ink, "%.0f%% coupled", s.clutch * 100);
        if (s.hybrid)
        {
            p.label(16, 145, 13, s.battery_soc < 0.15f ? amber : green, "BATTERY %.0f%%", s.battery_soc * 100);
            p.label(171, 145, 13, s.battery_temp >= s.battery_hot ? amber : ink, "%.0f C", s.battery_temp);
            p.bar(16, 169, 272, 6, s.battery_soc, green);
            p.label(16, 193, 12, s.battery_kw < 0 ? green : muted, "%s %.1f kW",
                s.battery_kw < 0 ? "REGEN" : "BATTERY DRAW", std::fabs(s.battery_kw));
        }
        else
        {
            p.text(16, 147, 13, muted, "COMBUSTION POWERTRAIN");
            p.text(16, 175, 12, muted, "No hybrid battery fitted");
        }
        p.right(288, 193, 12, muted, s.differential.c_str());
    }

    // downforce, drag and ride height, aero_w x aero_h
    inline void draw_aero(const painter& p, const snapshot& s)
    {
        p.card(0, 0, aero_w, aero_h, "AERO / PLATFORM", "MEASURED");
        if (s.aero_valid)
        {
            p.label(16, 37, 23, cyan, "%.2f kN", (s.front_downforce + s.rear_downforce) * 0.001f);
            p.text(16, 66, 11, muted, "DOWNFORCE");
            p.label(173, 37, 23, amber, "%.2f kN", s.drag * 0.001f);
            p.text(173, 66, 11, muted, "DRAG");
            p.label(16, 94, 12, muted, "F %.2f / R %.2f kN", s.front_downforce * 0.001f, s.rear_downforce * 0.001f);
            p.label(16, 124, 12, ink, "RIDE HEIGHT  %.0f mm", s.ride_height * 1000);
        }
        else
        {
            p.text(16, 45, 17, muted, "Awaiting aero data");
            p.text(16, 81, 12, muted, "Forces appear when available");
        }
    }

    enum class trace_kind { speed, pedals, travel };

    // eight second strip chart, w x history_h
    inline void draw_history(const painter& p, const snapshot& s, const history& h, double now, float w, trace_kind kind)
    {
        char note[48];
        if (kind == trace_kind::speed)
            std::snprintf(note, sizeof(note), "km/h   %.2f km", s.distance * 0.001);
        else if (kind == trace_kind::pedals)
            std::snprintf(note, sizeof(note), "TC CUT %.0f%%", s.tc_reduction * 100);
        else
            std::snprintf(note, sizeof(note), "%s", "");
        const char* titles[] = {"SPEED HISTORY", "PEDAL HISTORY", "SUSPENSION TRAVEL %"};
        p.card(0, 0, w, history_h, titles[static_cast<int>(kind)], note);

        const float x = 16, plot_w = w - 32;
        for (int grid = 0; grid <= 4; ++grid)
            p.line(x + grid * plot_w / 4, 35, x + grid * plot_w / 4, 82, track);
        p.line(x, 82, x + plot_w, 82, track);
        p.text(x, 89, 10, muted, "-8 s");
        p.right(x + plot_w, 89, 10, muted, "NOW");

        if (kind == trace_kind::speed)
        {
            float speed_max = 50;
            for (int i = 0; i < h.count; ++i)
                if (now - h.at(i).time <= history::duration)
                    speed_max = std::max(speed_max, std::ceil(h.at(i).speed / 50) * 50);
            p.label(x + 4, 30, 10, muted, "%.0f", speed_max);
            trace(p, h, now, x, 43, plot_w, 39, speed_max, cyan, [](const sample& a) { return a.speed; });
        }
        else if (kind == trace_kind::pedals)
        {
            p.text(x + 4, 30, 10, muted, "100");
            const float legend_x = x + plot_w * 0.5f - 50;
            p.rect(legend_x, 94, 18, 2, cyan, 1);
            p.text(legend_x + 22, 89, 10, muted, "THR");
            p.rect(legend_x + 56, 94, 18, 2, red, 1);
            p.text(legend_x + 78, 89, 10, muted, "BRK");
            trace(p, h, now, x, 40, plot_w, 42, 1, cyan, [](const sample& a) { return a.throttle; });
            trace(p, h, now, x, 40, plot_w, 42, 1, red, [](const sample& a) { return a.brake; });
        }
        else
        {
            p.text(x + 4, 30, 10, muted, "100");
            const char* names[] = {"FL", "FR", "RL", "RR"};
            for (int i = 0; i < 4; ++i)
            {
                trace(p, h, now, x, 40, plot_w, 42, 1, wheel_colors[i], [i](const sample& a) { return a.travel[i]; });
                p.rect(w - 136 + i * 30.0f, 19, 18, 2, wheel_colors[i], 1);
                p.text(w - 136 + i * 30.0f + 1, 22, 9, muted, names[i]);
            }
        }
    }

    inline void draw_live(const snapshot& s)
    {
        const float scale = std::min(ImGui::GetContentRegionAvail().x / 320.0f, ImGui::GetFontSize() / 14.0f);
        const painter p{ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), scale};
        ImGui::Dummy(ImVec2(320 * scale, 264 * scale));
        const char* names[] = {"FL", "FR", "RL", "RR"};
        for (int i = 0; i < 4; ++i)
        {
            const auto& w = s.wheels[i];
            const auto tile = p.at((i % 2) * 164.0f, (i / 2) * 94.0f);
            tile.rect(0, 0, 156, 87, tile.fill, 6);
            tile.text(8, 6, 14, wheel_colors[i], names[i]);
            tile.label(34, 6, 14, heat(w.core, s), "%.0f C", w.core);
            const bool sliding = w.saturation >= 0.95f;
            if (!w.grounded || w.abs || sliding)
                tile.right(148, 6, 13, w.abs ? cyan : amber, !w.grounded ? "AIR" : w.abs ? "ABS" : "SLIDE");
            else
                tile.label(88, 6, 13, ink, "%.2f kN", w.load * 0.001f);
            for (int zone = 0; zone < 3; ++zone)
                tile.rect(8 + 48.0f * zone, 25, 44, 4, heat(w.surface[zone], s), 2);
            tile.label(8, 34, 13, ink, "%.1f PSI", w.pressure * psi_per_bar);
            if (w.damage > 0.1f)
                tile.label(80, 34, 13, red, "Dmg %.0f%%", w.damage * 100);
            else
                tile.label(80, 34, 13, w.wear > 0.7f ? red : muted, "Wear %.0f%%", w.wear * 100);
            tile.label(8, 52, 12, w.brake_efficiency < 0.8f ? red : muted, "Brk %.0f C", w.brake_temp);
            tile.label(80, 52, 12, sliding ? amber : ink, "Grip %.0f%%", w.saturation * 100);
            tile.bar(8, 73, 140, 5, w.saturation, sliding ? amber : green);
            if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(tile.origin, tile.point(156, 87)))
            {
                if (ImGui::BeginTooltip())
                {
                    const float zoom = ImGui::GetFontSize() / 12.0f;
                    draw_corner({ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), zoom}, 0, 0, i, s);
                    ImGui::Dummy(ImVec2(corner_w * zoom, corner_h * zoom));
                    ImGui::EndTooltip();
                }
            }
        }
        p.label(0, 190, 13, ink, "Lat %+.2f g", s.lateral_g);
        p.label(101, 190, 13, ink, "Long %+.2f g", s.longitudinal_g);
        if (s.turbo)
        {
            p.label(211, 190, 13, cyan, "Boost %.2f bar", s.boost);
            p.bar(211, 207, 105, 3, s.boost / std::max(s.boost_max, 0.01f), cyan);
        }
        p.text(0, 218, 12, muted, "THR");
        p.bar(35, 221, 119, 6, s.throttle, cyan);
        p.text(164, 218, 12, muted, "BRK");
        p.bar(199, 221, 119, 6, s.brake, red);
        p.label(0, 241, 13, muted, "Steer %+.0f%%", s.steering * 100);
        if (s.tc_level)
            p.label(101, 241, 13, s.tc_active ? green : muted, "TC %d  cut %.0f%%", s.tc_level, s.tc_reduction * 100);
        else
            p.text(101, 241, 13, muted, "TC Off");
        p.label(211, 241, 13, muted, "%.2f km", s.distance * 0.001);
    }

    inline void draw_instruments(const snapshot& s, const history& h, double now)
    {
        const float width = ImGui::GetContentRegionAvail().x;
        auto panel = [width](float w, float height)
        {
            const float scale = std::min(width / w, 1.6f);
            const auto origin = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(width, height * scale));
            return painter{ImGui::GetWindowDrawList(), ImVec2(origin.x + (width - w * scale) * 0.5f, origin.y), scale};
        };
        if (!s.full_simulation)
        {
            ImGui::TextWrapped("Traffic physics only reports motion and inputs. Choose Full physics in Setup for more data.");
            draw_inputs(panel(inputs_w, inputs_h), s);
            return;
        }
        static int instrument = 0;
        ImGui::SetNextItemWidth(-1);
        ImGui::Combo("##instrument", &instrument, "Tires and brakes\0Dynamics and inputs\0Powertrain and aero\0Chassis and suspension\0");
        if (instrument == 0)
        {
            static int wheel = 0;
            const char* names[] = {"FL", "FR", "RL", "RR"};
            const float button_width = (width - 3 * ImGui::GetStyle().ItemSpacing.x) / 4;
            for (int i = 0; i < 4; ++i)
            {
                if (i) ImGui::SameLine();
                if (ImGui::Selectable(names[i], wheel == i, 0, ImVec2(button_width, ImGui::GetFrameHeight())))
                    wheel = i;
            }
            draw_corner(panel(corner_w, corner_h), 0, 0, wheel, s);
        }
        else if (instrument == 1)
        {
            draw_g_force(panel(g_force_w, g_force_h), s, h, now);
            draw_inputs(panel(inputs_w, inputs_h), s);
            draw_history(panel(g_force_w, history_h), s, h, now, g_force_w, trace_kind::speed);
            draw_history(panel(g_force_w, history_h), s, h, now, g_force_w, trace_kind::pedals);
        }
        else if (instrument == 2)
        {
            draw_powertrain(panel(powertrain_w, powertrain_h), s);
            draw_aero(panel(aero_w, aero_h), s);
        }
        else
        {
            draw_history(panel(aero_w, history_h), s, h, now, aero_w, trace_kind::travel);
            draw_chassis(panel(chassis_w, chassis_h), s);
        }
    }
}
