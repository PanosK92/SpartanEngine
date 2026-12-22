/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/vector3.h"
#include <cmath>
#include <cstdint>
#include <vector>

namespace spartan
{
    class Car;

    // Store only sources actually emitting at this instant. Positions of moving
    // sources are offsets from the sampled chassis, skid edges stay on the road.
    struct CarReplayEffects
    {
        static constexpr uint32_t smoke_start = 36; // follows CarSurfaceEffects::State::emitters
        static constexpr uint32_t source_count = smoke_start + 4;
        struct Source
        {
            uint32_t index = 0;
            math::Vector3 offset, launch, color, end_color, normal;
            float rate = 0, radius = 0, start_size = 0, end_size = 0, opacity = 0, plane = 0, cone = 0;
            float glow = 0, heat = 0;
            math::Vector3 center, axis;
            float vortex = 0, vortex_radius = 0, wake = 0, rollup = 0;
            float lifetime = 0, inheritance = 0, blend = 0, decay = 0, turbulence = 0, churn = 0;
            bool HasGlow() const { return index >= 8 && index < 12; }
            bool HasHeat() const { return (index >= 12 && index < 16) || index >= smoke_start; }
            bool HasVortex() const { return (index >= 4 && index < 8) || index >= smoke_start; }
        };
        struct Mark
        {
            uint32_t index = 0;
            math::Vector3 left, right, normal;
            float distance = 0, intensity = 0, patch = 0, patch_length = 0;
        };
        float film = 0;
        std::vector<Source> sources;
        std::vector<Mark> marks;

        bool HasSplash() const
        {
            // The droplet cone opens beyond 0.4 radians in standing water.
            for (const auto& s : sources)
                if (s.index >= 16 && s.index < 20 && s.cone > 0.405f && s.rate > 1.f)
                    return true;
            return false;
        }

        template<typename Visitor>
        bool Visit(Visitor visit)
        {
            auto vector = [&](math::Vector3& v) { return visit(v.x) && visit(v.y) && visit(v.z); };
            auto list = [&](auto& entries, uint32_t limit, auto fields)
            {
                float count = static_cast<float>(entries.size());
                if (!visit(count) || !(count >= 0 && count <= limit) || std::floor(count) != count)
                    return false;
                entries.resize(static_cast<size_t>(count));
                uint32_t first = 0;
                for (auto& entry : entries)
                {
                    float index = static_cast<float>(entry.index);
                    if (!visit(index) || !(index >= first && index < limit) || std::floor(index) != index)
                        return false;
                    entry.index = static_cast<uint32_t>(index);
                    first = entry.index + 1;
                    if (!fields(entry)) return false;
                }
                return true;
            };
            return visit(film) && film >= 0 && film <= 2 && list(sources, source_count, [&](Source& s)
            {
                return vector(s.offset) && vector(s.launch) && vector(s.color) && vector(s.end_color) &&
                    visit(s.rate) && s.rate >= 0 && s.rate <= 10000 && visit(s.radius) &&
                    visit(s.start_size) && visit(s.end_size) && visit(s.opacity) && visit(s.cone) &&
                    (s.index >= smoke_start || (vector(s.normal) && visit(s.plane))) &&
                    (!s.HasGlow() || visit(s.glow)) && (!s.HasHeat() || visit(s.heat)) &&
                    (!s.HasVortex() || (vector(s.center) && vector(s.axis) && visit(s.vortex) &&
                        visit(s.vortex_radius) && visit(s.wake) && visit(s.rollup))) &&
                    (s.index < smoke_start || (visit(s.lifetime) && s.lifetime > 0 && s.lifetime <= 60 &&
                        visit(s.inheritance) && visit(s.blend) && visit(s.decay) && visit(s.turbulence) && visit(s.churn)));
            }) && list(marks, 4, [&](Mark& m)
            {
                return vector(m.left) && vector(m.right) && vector(m.normal) && visit(m.distance) &&
                    m.distance >= 0 && visit(m.intensity) && m.intensity >= 0 && m.intensity <= 1 &&
                    visit(m.patch) && m.patch >= 0 && m.patch <= 1 && (m.patch <= 0 || visit(m.patch_length));
            });
        }

        template<typename Visitor>
        bool Visit(Visitor visit) const { return CarReplayEffects(*this).Visit(visit); }
    };

    void CaptureCarReplayEffects(Car* car, CarReplayEffects& effects);
    void ReplayCarSkidMarks(Car* car, const CarReplayEffects& effects, float source_time);
    void SubmitCarReplayEffects(Car* car, const CarReplayEffects& effects, const math::Vector3& velocity,
        float source_time, float source_step);
    void ResetCarReplayEffects();
}
