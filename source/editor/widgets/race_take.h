/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <string>
#include <vector>
#include "math/vector3.h"
#include "math/quaternion.h"

namespace race_take
{
    using spartan::math::Vector3;
    using spartan::math::Quaternion;

    struct Pose
    {
        Vector3 position = Vector3(0, 0, 0);
        Quaternion rotation = Quaternion(0, 0, 0, 1);

        template<typename Visit>
        bool VisitFields(Visit visit)
        {
            auto& v = position;
            auto& q = rotation;
            return visit(v.x) && visit(v.y) && visit(v.z) && visit(q.x) && visit(q.y) && visit(q.z) && visit(q.w)
                && q.LengthSquared() > .9f && q.LengthSquared() < 1.1f;
        }

        static Pose Blend(const Pose& a, const Pose& b, float t)
        {
            return {Vector3::Lerp(a.position, b.position, t), Quaternion::Lerp(a.rotation, b.rotation, t)};
        }
    };

    struct Vehicle
    {
        Pose root;
        std::array<Pose, 4> wheels;
        std::array<Pose, 4> calipers;
        std::array<Vector3, 4> spin = {}; // Derived at playback, not stored in the take.
        Vector3 velocity = Vector3(0, 0, 0); // World motion at the sequencer rate, also derived.
        Vector3 lamps = Vector3(0, 0, 0);

        template<typename Visit>
        bool VisitFields(Visit visit)
        {
            if (!root.VisitFields(visit)) return false;
            for (auto& wheel : wheels) if (!wheel.VisitFields(visit)) return false;
            for (auto& caliper : calipers) if (!caliper.VisitFields(visit)) return false;
            return visit(lamps.x) && visit(lamps.y) && visit(lamps.z);
        }

        // Always use adjacent source rotations for wheel blur, even when output skips frames.
        static Vehicle Blend(const Vehicle& x, const Vehicle& y, float t, float dt, float rate)
        {
            Vehicle car;
            car.root = Pose::Blend(x.root, y.root, t);
            car.lamps = Vector3::Lerp(x.lamps, y.lamps, t);
            for (size_t j = 0; j < car.wheels.size(); ++j)
            {
                car.wheels[j] = Pose::Blend(x.wheels[j], y.wheels[j], t);
                car.calipers[j] = Pose::Blend(x.calipers[j], y.calipers[j], t);
                const Quaternion delta = y.wheels[j].rotation * x.wheels[j].rotation.Inverse();
                const Vector3 axis(delta.x, delta.y, delta.z);
                const float length = axis.Length();
                if (length > 1.e-6f && dt > 1.e-5f)
                {
                    const float angle = 2.f * std::atan2(length, std::abs(delta.w));
                    car.spin[j] = axis * (std::copysign(angle, delta.w) * rate / dt / length);
                }
            }
            return car;
        }
    };

    struct Frame
    {
        float time = 0;
        std::array<Vehicle, 4> cars;
        Pose driver;
    };

    struct Highlight
    {
        float time = 0;
        float gap = 0;
        float speed = 0;
        int rival = 0;
        bool braking = false;
    };

    struct Take
    {
        static constexpr size_t limit = 36000;
        std::array<std::string, 4> models;
        std::vector<Frame> frames;

        float Duration() const { return frames.empty() ? 0.f : frames.back().time; }

        // Local minima of the player-to-rival gap. Ignore stationary grids and recovery jumps.
        std::vector<Highlight> Highlights() const
        {
            std::vector<Highlight> result;
            for (size_t i = 1; i + 1 < frames.size(); ++i)
            {
                const Frame& frame = frames[i];
                const auto& player = frame.cars[0];
                const float dt = frame.time - frames[i - 1].time;
                if (dt <= 0 || dt > .2f) continue;
                const float speed = Vector3::Distance(player.root.position, frames[i - 1].cars[0].root.position) / dt;
                if (speed < 8 || speed > 120) continue;
                for (int j = 1; j < 4; ++j)
                {
                    auto gap = [j](const Frame& f)
                    {
                        return Vector3::Distance(f.cars[0].root.position, f.cars[j].root.position);
                    };
                    const float d = gap(frame);
                    if (d > 25 || d >= gap(frames[i - 1]) || d > gap(frames[i + 1])) continue;
                    const bool braking = player.lamps.z > .3f || frame.cars[j].lamps.z > .3f;
                    Highlight moment{frame.time, d, speed * 3.6f, j, braking};
                    if (result.empty() || frame.time - result.back().time > 3.f)
                        result.push_back(moment);
                    else if (d < result.back().gap)
                        result.back() = moment;
                }
            }
            return result;
        }

        // Absolute time sampling also works for reverse seeks and out-of-order stills.
        Frame Sample(float time, float rate = 1.f) const
        {
            if (frames.empty()) return {};
            if (!(time > 0)) return frames.front();
            if (time >= Duration()) return frames.back();
            auto next = std::lower_bound(frames.begin(), frames.end(), time,
                [](const Frame& frame, float t) { return frame.time < t; });
            const Frame& a = *(next - 1);
            const Frame& b = *next;
            const float t = (time - a.time) / (b.time - a.time);
            Frame result;
            result.time = time;
            for (size_t i = 0; i < result.cars.size(); ++i)
            {
                const Vehicle& x = a.cars[i];
                const Vehicle& y = b.cars[i];
                Vehicle& car = result.cars[i];
                // A recovery is a cut, never fly a car backwards across the track.
                const bool cut = Vector3::DistanceSquared(x.root.position, y.root.position) > 400.f;
                if (cut)
                    car = t < 1.f ? x : y;
                else
                {
                    car = Vehicle::Blend(x, y, t, b.time - a.time, rate);
                    // Spread the speed estimate over several physics steps. Their
                    // counts vary per render frame, even at constant throttle.
                    const Frame* begin = &a;
                    const Frame* end = &b;
                    auto position = [i](const Frame* f) { return f->cars[i].root.position; };
                    while (begin > &frames.front() && time - begin->time < .04f &&
                           Vector3::DistanceSquared(position(begin), position(begin - 1)) < 400.f)
                        --begin;
                    while (end < &frames.back() && end->time - time < .04f &&
                           Vector3::DistanceSquared(position(end), position(end + 1)) < 400.f)
                        ++end;
                    if (end->time - begin->time > 1.e-5f)
                        car.velocity = (position(end) - position(begin)) * (rate / (end->time - begin->time));
                }
                if (i == 0)
                    result.driver = cut ? (t < 1.f ? a.driver : b.driver) : Pose::Blend(a.driver, b.driver, t);
            }
            return result;
        }

        // Editor-local cache. Store only floats, never pointers, entity ids or compiler padding.
        template<typename Visit>
        static bool VisitFrame(Frame& frame, Visit visit)
        {
            if (!visit(frame.time) || !frame.driver.VisitFields(visit)) return false;
            for (auto& car : frame.cars)
                if (!car.VisitFields(visit)) return false;
            return true;
        }

        bool Save(const std::string& path) const
        {
            if (frames.size() < 2 || frames.size() > limit) return false;
            for (const auto& model : models)
                if (model.empty() || model.size() >= 1024 || model.find_first_of("\r\n") != std::string::npos) return false;
            std::ofstream file(path, std::ios::binary);
            file << "SP_RACE_2\n";
            for (const auto& model : models) file << model << '\n';
            file << frames.size() << '\n';
            for (auto frame : frames)
            {
                if (!VisitFrame(frame, [&](float f) { return std::isfinite(f) && file.write(reinterpret_cast<const char*>(&f), sizeof(f)); }))
                    return false;
            }
            file.close();
            return file.good();
        }

        bool Load(const std::string& path)
        {
            std::ifstream file(path, std::ios::binary);
            char signature[32], name[1024];
            size_t count = 0;
            Take loaded;
            if (!file.getline(signature, sizeof(signature))) return false;
            const bool single_make = std::string(signature) == "SP_RACE_1";
            if (!single_make && std::string(signature) != "SP_RACE_2") return false;
            for (auto& model : loaded.models)
            {
                if (!file.getline(name, sizeof(name)) || !name[0]) return false;
                if (single_make)
                {
                    loaded.models.fill(name);
                    break;
                }
                model = name;
            }
            if (!(file >> count) || file.get() != '\n' || count < 2 || count > limit) return false;
            for (size_t i = 0; i < count; ++i)
            {
                Frame frame;
                if (!VisitFrame(frame, [&](float& f) { return file.read(reinterpret_cast<char*>(&f), sizeof(f)) && std::isfinite(f); }) ||
                    (i == 0 ? frame.time != 0 : frame.time <= loaded.Duration()))
                    return false;
                loaded.frames.push_back(frame);
            }
            if (file.peek() != std::char_traits<char>::eof()) return false;
            *this = std::move(loaded);
            return true;
        }
    };
}
