/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================
#include "pch.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../math/quaternion.h"
//===========================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    void register_math(lua_State* state)
    {
        visual::enumeration<Intersection>(state, "Intersection", {
            {"Outside", Intersection::Outside},
            {"Inside",       Intersection::Inside},
            {"Intersects",   Intersection::Intersects}
            });

        visual::usertype<BoundingBox>(state, "BoundingBox",
            "new", visual::Constructors<BoundingBox(), BoundingBox(Vector3, Vector3)>{},

            visual::meta::equal_to, [](const BoundingBox& a, const BoundingBox& b) { return a == b; },

            "Intersects",               visual::overload(
                [](const BoundingBox& Self, const Vector3& Point) { return Self.Intersects(Point); },
                [](const BoundingBox& Self, const BoundingBox& Other) { return Self.Intersects(Other); }),

            "Contains",                 &BoundingBox::Contains,
            "Merge",                    &BoundingBox::Merge,
            "GetClosestPoint",          &BoundingBox::GetClosestPoint,
            "GetCenter",                &BoundingBox::GetCenter,
            "GetSize",                  &BoundingBox::GetSize,
            "GetExtents",               &BoundingBox::GetExtents,
            "GetVolume",                &BoundingBox::GetVolume,

            "GetMin",                   &BoundingBox::GetMin,
            "GetMax",                   &BoundingBox::GetMax

            );

        // The float constructor also accepts Lua integers. An int overload can round
        // fractional arguments before the float overload is tried in optimized builds.
        visual::usertype<Vector2>(state, "Vector2",
            "new", visual::Constructors<Vector2(), Vector2(const Vector2&), Vector2(float, float)>{},

            "x", &Vector2::x,
            "y", &Vector2::y,

            // Addition
            visual::meta::addition, visual::overload(
                [](const Vector2& LHS, const Vector2& RHS) { return LHS + RHS; },
                [](const Vector2& LHS, float RHS) { return LHS + RHS; }
            ),

            // Subtraction
            visual::meta::subtraction, visual::overload(
                [](const Vector2& LHS, const Vector2& RHS) { return LHS - RHS; },
                [](const Vector2& LHS, float RHS) { return LHS - RHS; }
            ),

            // Multiplication
            visual::meta::multiplication, visual::overload(
                [](const Vector2& LHS, const Vector2& RHS) { return LHS * RHS; },
                [](const Vector2& LHS, float RHS) { return LHS * RHS; }
            ),

            // Division
            visual::meta::division, visual::overload(
                [](const Vector2& LHS, const Vector2& RHS) { return LHS / RHS; },
                [](const Vector2& LHS, float RHS) { return LHS / RHS; }
            ),

            // Unary minus
            visual::meta::unary_minus, [](const Vector2& V) { return -V; },

            // Equality
            visual::meta::equal_to, [](const Vector2& LHS, const Vector2& RHS) { return LHS == RHS; },

            // To string
            visual::meta::to_string, [](const Vector2& V)
            {
                return "Vector2(" + std::to_string(V.x) + ", " + std::to_string(V.y) + ")";
            },

            // Length
            visual::meta::length, [](const Vector2& V) { return 2; },

            // Index access
            visual::meta::index, [](const Vector2& V, int index) -> float {
                if (index == 1)
                {
                    return V.x;
                }
                if (index == 2)
                {
                    return V.y;
                }
                throw std::out_of_range("Vector2 index out of range (1-2)");
            },

            visual::meta::new_index, [](Vector2& V, int index, float value) {
                if (index == 1)
                {
                    V.x = value;
                }
                else if (index == 2)
                {
                    V.y = value;
                }
                else
                {
                    throw std::out_of_range("Vector2 index out of range (1-2)");
                }
            },

            // Utility methods
            "Length", [](const Vector2& V) { return V.Length(); },
            "LengthSquared", [](const Vector2& V) { return V.LengthSquared(); },
            "Normalize", [](Vector2& V) { return V.Normalize(); },
            "Normalized", [](const Vector2& V) { return V.Normalized(); },
            "Distance", [](const Vector2& V, const Vector2& Other) { return Vector2::Distance(V, Other); },
            "DistanceSquared", [](const Vector2& V, const Vector2& Other) { return Vector2::DistanceSquared(V, Other); }
        );


        visual::usertype<Vector3>(state, "Vector3",
            "new", visual::Constructors<Vector3(), Vector3(const Vector3&), Vector3(float, float, float)>{},

            "x", &Vector3::x,
            "y", &Vector3::y,
            "z", &Vector3::z,

            // Addition
            visual::meta::addition, visual::overload(
                [](const Vector3& LHS, const Vector3& RHS) { return LHS + RHS; },
                [](const Vector3& LHS, float RHS) { return LHS + RHS; }
            ),

            // Subtraction
            visual::meta::subtraction, visual::overload(
                [](const Vector3& LHS, const Vector3& RHS) { return LHS - RHS; },
                [](const Vector3& LHS, float RHS) { return LHS - RHS; }
            ),

            // Multiplication
            visual::meta::multiplication, visual::overload(
                [](const Vector3& LHS, const Vector3& RHS) { return LHS * RHS; },
                [](const Vector3& LHS, float RHS) { return LHS * RHS; }
            ),

            // Division
            visual::meta::division, visual::overload(
                [](const Vector3& LHS, const Vector3& RHS) { return LHS / RHS; },
                [](const Vector3& LHS, float RHS) { return LHS / RHS; }
            ),

            // Unary minus
            visual::meta::unary_minus, [](const Vector3& V) { return -V; },

            // Equality
            visual::meta::equal_to, [](const Vector3& LHS, const Vector3& RHS) { return LHS == RHS; },

            // To string
            visual::meta::to_string, [](const Vector3& V)
            {
                return "Vector3(" + std::to_string(V.x) + ", " + std::to_string(V.y) + ", " + std::to_string(V.z) + ")";
            },

            // Length
            visual::meta::length, [](const Vector3& V) { return 3; },

            // Index access
            visual::meta::index, [](const Vector3& V, int index) -> float
            {
                if (index == 1)
                {
                    return V.x;
                }
                if (index == 2)
                {
                    return V.y;
                }
                if (index == 3)
                {
                    return V.z;
                }
                throw std::out_of_range("Vector3 index out of range (1-3)");
            },

            visual::meta::new_index, [](Vector3& V, int index, float value)
            {
                if (index == 1)
                {
                    V.x = value;
                }
                else if (index == 2)
                {
                    V.y = value;
                }
                else if (index == 3)
                {
                    V.z = value;
                }
                else
                {
                    throw std::out_of_range("Vector3 index out of range (1-3)");
                }
            },

            // Utility methods
            "Length", [](const Vector3& V) { return V.Length(); },
            "LengthSquared", [](const Vector3& V) { return V.LengthSquared(); },
            "Normalize", [](Vector3& V) { return V.Normalize(); },
            "Normalized", [](const Vector3& V) { return V.Normalized(); },
            "Dot", [](const Vector3& V, const Vector3& Other) { return V.Dot(Other); },
            "Cross", [](const Vector3& V, const Vector3& Other) { return Vector3::Cross(V, Other); },
            "Distance", [](const Vector3& V, const Vector3& Other) { return Vector3::Distance(V, Other); },
            "DistanceSquared", [](const Vector3& V, const Vector3& Other) { return Vector3::DistanceSquared(V, Other); }
        );

        register_math_rotation(state);
    }
}
