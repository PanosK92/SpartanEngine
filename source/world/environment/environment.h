// Earth environment shared by world lighting and vehicle boundary conditions.
#pragma once
#include "../../math/vector3.h"
#include "../../math/vector2.h"
namespace pugi { class xml_node; }

namespace spartan
{
    struct EnvironmentSettings
    {
        double utc_days = 9665.25; // days since J2000 noon; 2026-06-18 18:00 UTC
        double latitude = 37.78, longitude = 20.90, elevation = 0; // degrees north/east, metres
        double time_scale = 200;
        float north_degrees = 0; // world +Z is north, +X east at zero
        float annual_temperature = 18, seasonal_amplitude = 9, daily_amplitude = 4;
        float sea_level_pressure = 101325; // Pa
        float rain = 0.0f, cloud_coverage = 0.8f;
        math::Vector3 wind = math::Vector3(6.928203f, 0.0f, -4.0f);
        float puddliness = 0.0f;
    };

    struct EnvironmentState
    {
        math::Vector3 sun, moon;
        math::Vector3 equatorial_x, equatorial_y, equatorial_z;
        float moon_fraction = 0, moon_radius = 0.0045f, sun_radius = 0.00465f;
        float air_temperature = 20, road_temperature = 20, air_density = 1.225f, pressure = 101325;
    };

    enum class SolarEvent { Dawn, Noon, Dusk, Midnight, GoldenHour };

    class Environment
    {
    public:
        static EnvironmentSettings GetSettings();
        static void Save(pugi::xml_node& node);
        static void Load(pugi::xml_node& world_node);
        static float GetRain();
        static void SetRain(float value);
        static float GetCloudCoverage();
        static void SetCloudCoverage(float value);
        static float GetCloudCoverageEffective();
        static const math::Vector3& GetWind();
        static void SetWind(const math::Vector3& wind);
        static math::Vector3 SampleWind(const math::Vector3& position, float time);
        static float GetPuddliness();
        static void SetPuddliness(float value);
        static const math::Vector2& GetCloudSeedOffset();
        static void ResetSpatialWeather();
        static void SetSettings(EnvironmentSettings settings);
        static bool SetDate(int year, int month, int day, int hour, int minute, double second);
        static void GetDate(int& year, int& month, int& day, int& hour, int& minute, double& second, bool real_time = false);
        static double GetDays(bool real_time = false);
        static float GetTimeOfDay(bool real_time = false); // UTC
        static void SetTimeOfDay(float fraction);
        static void Tick(double seconds);
        static bool SetSolarEvent(SolarEvent event);
        static EnvironmentState Evaluate(bool real_time, float clouds, float wind_speed);
        // sun altitude in degrees above the horizon at the given utc days, for the current location
        static float GetSunAltitude(double utc_days);
    };
}
