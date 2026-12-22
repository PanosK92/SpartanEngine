/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "race_take.h"
#include <cstdint>
#include <unordered_map>

namespace spartan { class Car; class Entity; }

namespace drive_actors
{
    class Actors
    {
    public:
        void Capture(spartan::Car* player, float time);
        void Begin(spartan::Car* player);
        void Apply(float time, float rate, float dt);
        void End();
        bool Save(std::ostream& stream) const;
        bool Load(std::istream& stream, float duration);
        bool Full() const { return full; }
        size_t Count() const { return tracks.size(); }
        size_t Missing() const { return missing; }

    private:
        struct Key
        {
            float time;
            race_take::Pose root;
            uint32_t visible;
        };

        struct CarPose
        {
            std::array<race_take::Pose, 4> wheels = {};
            std::array<spartan::math::Quaternion, 4> calipers = {};
            std::array<spartan::math::Vector3, 4> spin = {};
            spartan::math::Quaternion body;
            spartan::math::Vector3 lamps;
            int32_t indicator = 0;

            void Read(spartan::Car* car);
            void Apply(spartan::Car* car, const CarPose& next, float t, float rate) const;
            bool Valid() const;
        };

        struct Track
        {
            uint64_t id;
            std::string name, model;
            std::vector<Key> keys;
            std::vector<CarPose> cars; // empty for ordinary rigid bodies
        };

        // Only live during review. Look up by ID each frame in case play is stopped.
        struct Binding
        {
            uint64_t id;
            size_t track;
            race_take::Pose root;
            CarPose car;
            std::vector<uint64_t> renders;
        };

        std::vector<Track> tracks;
        std::unordered_map<uint64_t, size_t> indices;
        std::vector<Binding> bindings;
        size_t bytes = 0;
        size_t missing = 0;
        bool full = false;
    };
}
