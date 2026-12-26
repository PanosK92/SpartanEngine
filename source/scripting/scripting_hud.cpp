/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==============
#include "pch.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../ui/hud.h"
#include "../car/car.h"
#include "../car/car_physics.h"
#include "../car/car_simulation.h"
#include "../world/entity.h"
#include "../world/components/physics.h"
//=========================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    void register_hud(lua_State* state)
    {
        visual::table table(state, "Hud");

        table["GetSize"] = []() -> tuple<float, float>
        {
            const Vector2 size = hud::get_size();
            return { size.x, size.y };
        };

        table["GetMousePosition"] = []() -> tuple<float, float>
        {
            const Vector2 position = hud::get_mouse_position();
            return { position.x, position.y };
        };

        table["LoadFont"] = [](const string& name, const string& path) -> bool
        {
            return hud::load_font(name, path);
        };

        table["Rect"] = [](float x, float y, float w, float h, const Vector4& color, std::optional<float> rounding)
        {
            hud::rect(x, y, w, h, color, rounding.value_or(0.0f));
        };

        table["RectOutline"] = [](float x, float y, float w, float h, const Vector4& color, std::optional<float> thickness, std::optional<float> rounding)
        {
            hud::rect_outline(x, y, w, h, color, thickness.value_or(1.0f), rounding.value_or(0.0f));
        };

        table["RectGradient"] = [](float x, float y, float w, float h, const Vector4& top_left, const Vector4& top_right, const Vector4& bottom_right, const Vector4& bottom_left, std::optional<float> rounding)
        {
            hud::rect_gradient(x, y, w, h, top_left, top_right, bottom_right, bottom_left, rounding.value_or(0.0f));
        };

        table["Glass"] = [](float x, float y, float w, float h, std::optional<float> rounding, std::optional<float> alpha)
        {
            hud::glass(x, y, w, h, rounding.value_or(0.0f), alpha.value_or(1.0f));
        };

        table["Shadow"] = [](float x, float y, float w, float h, const Vector4& color, float spread, std::optional<float> rounding)
        {
            hud::shadow(x, y, w, h, color, spread, rounding.value_or(0.0f));
        };

        table["Line"] = [](float x1, float y1, float x2, float y2, const Vector4& color, std::optional<float> thickness)
        {
            hud::line(x1, y1, x2, y2, color, thickness.value_or(1.0f));
        };

        table["Circle"] = [](float x, float y, float radius, const Vector4& color, std::optional<float> thickness)
        {
            hud::circle(x, y, radius, color, thickness.value_or(0.0f));
        };

        table["Arc"] = [](float x, float y, float radius, float start, float end, const Vector4& color, std::optional<float> thickness, std::optional<Vector4> end_color)
        {
            hud::arc(x, y, radius, start, end, color, thickness.value_or(1.0f), end_color.value_or(color));
        };

        // What the driver's gauges show, for the car being driven or watched. Nil on foot and while a cutscene holds the car.
        table["GetCar"] = [](lua_State* lua) -> luau::Value
        {
            Car* car         = Car::GetViewed();
            Entity* root     = car && !car->IsCinematic() ? car->GetRootEntity() : nullptr;
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
            if (!physics)
            {
                return {};
            }

            const CarPhysics& vehicle    = CarPhysics::Get(*physics);
            ::car::Simulation* simulation = vehicle.GetVehicleSimulation();
            const char* gear             = vehicle.GetCurrentGearString();
            const Vector3 velocity       = physics->GetLinearVelocity();
            const float redline          = std::max(vehicle.GetRedlineRPM(), 1.0f);
            return luau::create_table_with(lua,
                "speed", velocity.Length() * 3.6f,
                "forward_speed", velocity.Dot(root->GetForward()),
                "yaw_rate", physics->GetAngularVelocity().y,
                "rpm", vehicle.GetEngineRPM(),
                "redline", redline,
                "max_rpm", simulation ? simulation->get_max_rpm() : redline * 1.07f,
                "limiter", simulation && simulation->get_rev_limiter_active(),
                "gear", string(gear ? gear : "N"),
                "shifting", vehicle.IsShifting(),
                "manual", vehicle.GetManualTransmission(),
                "throttle", vehicle.GetVehicleThrottle(),
                "handbrake", vehicle.GetVehicleHandbrake(),
                "abs", vehicle.IsAbsActiveAny(),
                "traction", vehicle.IsTcActive(),
                "drs", vehicle.GetDrsActive(),
                "line_lock", vehicle.IsBurnoutActive(),
                "turbo", vehicle.GetTurboEnabled(),
                "boost", vehicle.GetBoostPressure(),
                "boost_max", vehicle.GetBoostMaxPressure(),
                "nitrous", simulation ? simulation->get_condition().nitrous_kg : 0.0f,
                "nitrous_armed", simulation && simulation->get_nitrous_flow() > 0.0f,
                "nitrous_active", simulation && simulation->get_nitrous_delivery() > 0.0f,
                "oil", simulation ? simulation->get_condition().oil_quality : 1.0f,
                "chassis", simulation ? simulation->get_condition().chassis_quality : 1.0f,
                "telemetry", car->GetShowTelemetry());
        };

        table["Triangle"] = [](float x1, float y1, float x2, float y2, float x3, float y3, const Vector4& color)
        {
            hud::triangle(x1, y1, x2, y2, x3, y3, color);
        };

        table["Image"] = [](const string& path, float x, float y, float w, float h, std::optional<Vector4> color, std::optional<float> rounding, std::optional<float> zoom) -> bool
        {
            return hud::image(path, x, y, w, h, color.value_or(Vector4::One), rounding.value_or(0.0f), zoom.value_or(1.0f));
        };

        table["TextWidth"] = [](const string& text, float size, std::optional<string> font, std::optional<float> spacing) -> float
        {
            return hud::text_width(text, size, font.value_or("regular"), spacing.value_or(0.0f));
        };

        table["Text"] = [](const string& text, float x, float y, float size, const Vector4& color, std::optional<string> font, std::optional<float> align, std::optional<float> spacing) -> float
        {
            return hud::text(text, x, y, size, color, font.value_or("regular"), align.value_or(0.0f), spacing.value_or(0.0f));
        };
    }
}
