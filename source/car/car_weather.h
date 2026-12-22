/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../rendering/materials/surface_water.h"
namespace spartan
{
    class Car;
    // Submit each replay car after applying its pose and before WorldTicked.
    void SubmitReplayCarWeather(Car* car, const math::Vector3& velocity, float delta_time, float recorded_film = -1.0f);
    void ResetReplayLens();
    void TickCarWeather(float delta_time);
    void SetCarWashFilm(float foam, float wet, float edge, int mode);
    void ResetCarRain();
    void ClearCarWeather();
    void FillCarWeather(SurfaceWater& water);
}
