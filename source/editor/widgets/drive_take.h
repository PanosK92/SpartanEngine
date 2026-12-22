/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "drive_actors.h"
#include "world/environment/environment.h"
#include "car/car_replay_effects.h"
#include "car/drive_audio.h"
#include "math/matrix.h"
#include <deque>

namespace drive_take
{
    using race_take::Pose;
    using race_take::Vehicle;
    using race_take::Vector3;

    struct Joint
    {
        Pose pose;
        Vector3 scale;
    };

    struct Frame
    {
        float time = 0;
        Vehicle car;
        Pose body, steering, driver, camera;
        float fov = 90;
        std::vector<Joint> joints;
        spartan::CarReplayEffects effects;
        spartan::drive_audio::Frame audio;
        float day = 0, fraction = 0, rain = 0, clouds = 0, puddles = 0, wetness = 0, pooled = 0;
        Vector3 wind;

        template<typename Visit>
        bool VisitFields(Visit visit)
        {
            auto vector = [&](Vector3& v) { return visit(v.x) && visit(v.y) && visit(v.z); };
            if (!visit(time) || !car.VisitFields(visit) || !vector(car.velocity) ||
                !body.VisitFields(visit) || !steering.VisitFields(visit) || !driver.VisitFields(visit) ||
                !camera.VisitFields(visit) || !visit(fov) || fov <= 0 || fov >= 180 ||
                !visit(day) || !visit(fraction) || !visit(rain) || !visit(clouds) || !visit(puddles) ||
                !visit(wetness) || !visit(pooled) || !vector(wind) || !audio.Visit(visit) || !effects.Visit(visit))
                return false;
            float count = static_cast<float>(joints.size());
            if (!visit(count) || count < 0 || count > 512 || count != std::floor(count)) return false;
            joints.resize(static_cast<size_t>(count));
            for (auto& joint : joints)
                if (!joint.pose.VisitFields(visit) || !vector(joint.scale)) return false;
            return true;
        }
    };

    struct Moment { float time; bool splash; };

    struct Take
    {
        std::string world, model;
        // Appending must not relocate the entire take in the middle of a drive.
        std::deque<Frame> frames;
        drive_actors::Actors actors;
        std::vector<Moment> moments;
        size_t bytes = 0;
        static constexpr size_t budget = 256 * 1024 * 1024;

        float Duration() const { return frames.empty() ? 0.f : frames.back().time; }

        void Append(Frame&& frame)
        {
            bool splash = frame.effects.HasSplash();
            if (splash && (frames.empty() || !frames.back().effects.HasSplash()))
                moments.push_back({frame.time, true});
            if (frame.audio.impact > 0 && (frames.empty() || frames.back().audio.impact <= 0))
                moments.push_back({frame.time, false});
            bytes += sizeof(Frame) + frame.joints.capacity() * sizeof(Joint)
                + frame.effects.sources.capacity() * sizeof(spartan::CarReplayEffects::Source)
                + frame.effects.marks.capacity() * sizeof(spartan::CarReplayEffects::Mark);
            frames.push_back(std::move(frame));
        }

        auto After(float time) const
        {
            return std::upper_bound(frames.begin(), frames.end(), time,
                [](float t, const Frame& f) { return t < f.time; });
        }

        // Source time is absolute. A teleport is a cut, never a path across the map.
        Frame Sample(float time, float rate) const
        {
            const auto next = After(time);
            if (next == frames.end()) return frames.back();
            if (next == frames.begin()) return frames.front();
            const auto& a = *std::prev(next);
            const auto& b = *next;
            if (Vector3::DistanceSquared(a.car.root.position, b.car.root.position) > 400.f) return a;
            const float dt = b.time - a.time;
            const float t = (time - a.time) / dt;
            Frame result = a;
            result.audio.BlendTowards(b.audio, t);
            result.car = Vehicle::Blend(a.car, b.car, t, dt, rate);
            result.car.velocity = Vector3::Lerp(a.car.velocity, b.car.velocity, t);
            result.driver = Pose::Blend(a.driver, b.driver, t);
            result.body = Pose::Blend(a.body, b.body, t);
            result.steering = Pose::Blend(a.steering, b.steering, t);
            if (Vector3::DistanceSquared(a.camera.position, b.camera.position) < 100.f)
            {
                result.camera = Pose::Blend(a.camera, b.camera, t);
                result.fov = a.fov + (b.fov - a.fov) * t;
            }
            if (a.joints.size() == b.joints.size())
                for (size_t i = 0; i < a.joints.size(); ++i)
                    result.joints[i].pose = Pose::Blend(a.joints[i].pose, b.joints[i].pose, t);
            return result;
        }

        // Local binary cache. Validate field counts before allocation. Never
        // serialize engine objects, pointers or compiler-dependent padding.
        bool Save(const std::string& path) const
        {
            if (frames.size() < 2 || world.empty() || model.empty()) return false;
            std::ofstream file(path, std::ios::binary);
            file << "SP_DRIVE_1\n" << world << '\n' << model << '\n' << frames.size() << '\n';
            std::vector<float> data;
            for (auto frame : frames)
            {
                data.clear();
                if (!frame.VisitFields([&](float& f) { data.push_back(f); return std::isfinite(f); })) return false;
                const uint32_t length = static_cast<uint32_t>(data.size());
                if (!file.write(reinterpret_cast<const char*>(&length), sizeof(length)) ||
                    !file.write(reinterpret_cast<const char*>(data.data()), length * sizeof(float))) return false;
            }
            if (!actors.Save(file)) return false;
            file.close();
            return file.good();
        }

        // Call on a fresh candidate. Swap it in only after validation.
        bool Load(const std::string& path)
        {
            std::ifstream file(path, std::ios::binary);
            char line[1024];
            size_t count = 0;
            if (!file.getline(line, sizeof(line)) || std::string(line) != "SP_DRIVE_1" ||
                !file.getline(line, sizeof(line)) || !line[0]) return false;
            world = line;
            if (!file.getline(line, sizeof(line)) || !line[0]) return false;
            model = line;
            if (!(file >> count) || file.get() != '\n' || count < 2 || count > race_take::Take::limit) return false;
            std::vector<float> data;
            for (size_t i = 0; i < count; ++i)
            {
                uint32_t length = 0;
                if (!file.read(reinterpret_cast<char*>(&length), sizeof(length)) || length > 8192) return false;
                data.resize(length);
                if (!file.read(reinterpret_cast<char*>(data.data()), length * sizeof(float))) return false;
                size_t pos = 0;
                Frame frame;
                if (!frame.VisitFields([&](float& f) { return pos < length && std::isfinite(f = data[pos++]); }) ||
                    pos != length || (i == 0 ? frame.time != 0 : frame.time <= Duration()) || frame.time > 3600.f)
                    return false;
                Append(std::move(frame));
                if (bytes >= budget && i + 1 < count) return false;
            }
            return actors.Load(file, Duration()) && file.peek() == std::char_traits<char>::eof();
        }
    };

    enum class View { Timeline, Recorded, Chase, Free };

    struct Session
    {
        Take take;
        bool recording = false, reviewing = false;
        uint64_t player = 0, driver = 0, camera = 0, previous_camera = 0;
        float offset = 0, rate = 1, last = -1, focus = 0, exposure = 0;
        bool paused = false, animated = false, foot_ik = false, external = false;
        View view = View::Timeline;
        Frame live, sample;
        spartan::EnvironmentSettings environment;
        std::string name, message, previous_path, edits;
        float previous_time = 0, previous_duration = 0;
        bool previous_loop = false;
        double notice_until = 0;
        static constexpr const char* directory = "recordings/drives/";
        std::string Timeline() const { return directory + name + ".xml"; }
    };
}
