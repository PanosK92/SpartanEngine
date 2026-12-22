/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cmath>

namespace spartan
{
    class Car;

    namespace drive_audio
    {
        // Inputs to the player's two procedural sound sources. The recorded
        // controls survive a camera change without touching the drivetrain.
        struct Frame
        {
            float rpm = 0, throttle = 0, load = 0, boost = 0, torque = 0;
            float gearbox_rpm = 0, gear = 0, shifting = 0, limiter = 0, overrun = 0, starter = 0;
            float motor_rpm = 0, motor_load = 0, gain = 0;
            float squeal = 0, speed = 0, balance = 0;
            float impact = 0; // peak closing speed at a chassis contact in m/s

            // Avoid stepping the revs in slow motion. Keep gear, ignition and
            // contact events at their source times even between two samples.
            void BlendTowards(const Frame& next, float t)
            {
                rpm = std::lerp(rpm, next.rpm, t);
                throttle = std::lerp(throttle, next.throttle, t);
                load = std::lerp(load, next.load, t);
                boost = std::lerp(boost, next.boost, t);
                torque = std::lerp(torque, next.torque, t);
                gearbox_rpm = std::lerp(gearbox_rpm, next.gearbox_rpm, t);
                motor_rpm = std::lerp(motor_rpm, next.motor_rpm, t);
                motor_load = std::lerp(motor_load, next.motor_load, t);
                gain = std::lerp(gain, next.gain, t);
                squeal = std::lerp(squeal, next.squeal, t);
                speed = std::lerp(speed, next.speed, t);
                balance = std::lerp(balance, next.balance, t);
            }

            template<typename Visitor>
            bool Visit(Visitor visit)
            {
                return visit(rpm) && visit(throttle) && visit(load) && visit(boost) && visit(torque)
                    && visit(gearbox_rpm) && visit(gear) && visit(shifting) && visit(limiter) && visit(overrun)
                    && visit(starter) && visit(motor_rpm) && visit(motor_load) && visit(gain)
                    && visit(squeal) && visit(speed) && visit(balance) && visit(impact)
                    && gear >= -1 && gear <= 32 && gain >= 0 && gain <= 1 && impact >= 0;
            }
        };

        Frame Capture(Car* car);
        // Supply the strongest impact crossed since the previous sample, zero on a held frame.
        void Apply(Car* car, const Frame& frame, bool playing, bool seek);
        void Restore(Car* car);
    }
}
