/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#include "pch.h"
#include "car_physics.h"
#include "../world/camera_controller.h"
#include "car.h"
#include "../world/roads/road_race.h"
#include "ai_driver.h"
#include "../profiling/profiler.h"
#include "../physics/physics_world.h"
#include "car_hud.h"
#include "car_paints.h"
#include "car_simulation.h"
#include "car_debug.h"
#include "car_engine_sound_synthesis.h"
#include "car_tire_squeal_synthesis.h"
#include "car_surface_effects.h"
#include "../input/input.h"
#include "../ui/world_map.h"
#include "../core/window.h"
#include "../file_system/file_system.h"
#include "../rendering/materials/material.h"
#include "../rendering/renderer.h"
#include "../resource/resource_cache.h"
#include "../world/world.h"
#include "../world/world_systems.h"
#include "../world/entity.h"
#include "../world/components/audio_source.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/car_reset.h"
#include "../world/components/script.h"
#include "../world/components/spawn_point.h"
#include "../world/prefab.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include "../commands/console/console_commands.h"
#include "../../data/shaders/shared_lighting.h"
#include <atomic>
#include <mutex>
//==========================================

namespace spartan
{
    std::vector<Car*> Car::s_cars;
    Car* Car::s_spectated          = nullptr;
    bool Car::s_car_picker_on_foot = false;
    bool Car::s_paint_picker_hidden = false;

    // shared entities use external linkage and resolve lazily during world load
    Entity* default_camera = nullptr;

    namespace
    {
        // car prefabs are created from multiple world loading threads, s_cars is shared
        std::mutex car_list_mutex;
        std::once_flag audio_synthesizers_once;
        constexpr float car_spawn_margin = 1.0f;
        // how far from the car surface the player can be and still get in
        constexpr float car_enter_reach = 2.5f;
        // weave repeats per body uv unit for the carbon finish
        constexpr float carbon_weave_tiling = 40.0f;
        // lens glow over what the emissive presets author, a lit headlight or stop lamp has to read against a sunlit body
        // the white preset is 100k nits and the red one 2k, the position lamps stay there so they hold their red at night
        constexpr float lamp_gain_low_beam  = 4.0f;
        constexpr float lamp_gain_high_beam = 8.0f;
        constexpr float lamp_gain_position  = 1.0f;
        constexpr float lamp_gain_stop      = 75.0f;
        // pedal travel that closes the stop lamp switch
        constexpr float stop_lamp_pedal_threshold = 0.05f;
        // emergency stop signal, the lamps flash while the abs works and for a moment after so the rhythm does not stutter
        constexpr float stop_lamp_flash_hz   = 4.5f;
        constexpr float stop_lamp_flash_hold = 0.6f;
        constexpr float stop_lamp_flash_dim  = 0.03f;
        // seconds a lamp takes to cover most of the way to its switch, discharge burners warm up and cool down, leds are all but instant
        constexpr float lamp_rise_headlight = 0.1f;
        constexpr float lamp_fall_headlight = 0.14f;
        constexpr float lamp_blend_high_beam = 0.06f;
        constexpr float lamp_rise_position  = 0.04f;
        constexpr float lamp_fall_position  = 0.06f;
        constexpr float lamp_rise_stop      = 0.02f;
        constexpr float lamp_fall_stop      = 0.035f;
        constexpr float lamp_level_epsilon  = 1.0e-4f;

        // eases a lamp level towards its target, true while it is still moving
        bool approach_lamp_level(float& level, float target, float rise, float fall, float dt)
        {
            if (level == target)
            {
                return false;
            }

            level += (target - level) * (1.0f - expf(-dt / (target > level ? rise : fall)));
            if (fabsf(target - level) < lamp_level_epsilon)
            {
                level = target;
            }
            return true;
        }

        TConsoleVar<float> cvar_brake_glow("car.brake_glow", 1.0f, "scales the glow of hot brake rotors, 1 is the physical blackbody luminance (visible at dusk and night, faint in daylight like the real thing), 0 turns it off");

        // incandescence of an oxidised cast iron rotor (emissivity 0.85): planck's law integrated against the cie 1931 observer
        // nits is the luminance, r and g the linear srgb color normalised to unit luminance, blue is zero over this whole range
        // below 500 c the glow is under 0.003 nits, darker than anything else on screen, a rotor reads red hot from about 650 c
        struct BrakeGlowSample
        {
            float celsius;
            float nits;
            float r;
            float g;
        };
        constexpr BrakeGlowSample brake_glow_table[] =
        {
            {  500.0f,     0.0026f, 4.704f, 0.000f },
            {  550.0f,     0.0156f, 4.704f, 0.000f },
            {  600.0f,     0.0778f, 4.640f, 0.019f },
            {  650.0f,     0.3287f, 4.502f, 0.060f },
            {  700.0f,     1.2066f, 4.364f, 0.101f },
            {  750.0f,     3.9230f, 4.226f, 0.142f },
            {  800.0f,    11.4847f, 4.093f, 0.182f },
            {  850.0f,    30.6844f, 3.963f, 0.220f },
            {  900.0f,    75.6656f, 3.839f, 0.257f },
            {  950.0f,   173.8516f, 3.720f, 0.292f },
            { 1000.0f,   375.1868f, 3.607f, 0.326f },
            { 1100.0f,  1486.7486f, 3.397f, 0.389f },
            { 1200.0f,  4920.9958f, 3.207f, 0.445f },
            { 1300.0f, 14064.7893f, 3.037f, 0.495f },
        };
        // relative change in luminance worth a material upload, slower drifts are invisible
        constexpr float brake_glow_update_ratio = 0.02f;

        // luminance in nits and color of a rotor at a temperature, 0 below the table
        float get_brake_glow(float celsius, float& r, float& g)
        {
            constexpr size_t count = sizeof(brake_glow_table) / sizeof(brake_glow_table[0]);
            r = 0.0f;
            g = 0.0f;
            if (!std::isfinite(celsius) || celsius <= brake_glow_table[0].celsius)
            {
                return 0.0f;
            }

            celsius = std::min(celsius, brake_glow_table[count - 1].celsius);
            size_t upper = 1;
            while (upper < count - 1 && brake_glow_table[upper].celsius < celsius)
            {
                upper++;
            }

            // luminance grows exponentially with temperature, so it is interpolated in log space
            const BrakeGlowSample& a = brake_glow_table[upper - 1];
            const BrakeGlowSample& b = brake_glow_table[upper];
            const float t = (celsius - a.celsius) / (b.celsius - a.celsius);
            r = a.r + (b.r - a.r) * t;
            g = a.g + (b.g - a.g) * t;
            return expf(logf(a.nits) + (logf(b.nits) - logf(a.nits)) * t);
        }

        float get_car_lower_extent(const car::car_preset& preset)
        {
            const float wheel_extent = preset.suspension_height + std::max(preset.front_wheel_radius, preset.rear_wheel_radius);
            return std::max(preset.height * 0.5f, wheel_extent);
        }

        float get_body_visual_offset_y(const car::car_definition& definition, Physics* physics)
        {
            // The shared Ferrari mesh keeps its original origin correction. Using the
            // recipient's suspension height here would lower the buggy shell back
            // down to the wheels and cancel its extra chassis clearance.
            constexpr float ferrari_body_offset_y = -(1.116f * 0.5f + 0.3f) + 0.1f;
            return definition.body_is_placeholder
                ? ferrari_body_offset_y
                : CarPhysics::Get(*physics).GetVehicleSimulation()->get_chassis_visual_offset_y();
        }

        std::string to_lower_copy(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
            return value;
        }

        struct WheelSpot
        {
            math::Vector3 position_local;
            float radius;
            bool is_front = false;
        };

        // Measure the outer tire groups in the requested local space. A world-space
        // AABB would change the fit with the car's heading and distance from origin.
        std::vector<WheelSpot> measure_tires(Entity* root, const std::vector<Entity*>& hidden)
        {
            std::vector<WheelSpot> spots;
            auto is_tire = [](Entity* part) { return to_lower_copy(part->GetObjectName()).find("tire") != std::string::npos; };
            for (Entity* tire : hidden)
            {
                if (!is_tire(tire)) continue;
                Entity* parent = tire->GetParent();
                while (parent && parent != root && !is_tire(parent)) parent = parent->GetParent();
                if (parent != root) continue;

                math::BoundingBox bounds = math::BoundingBox::Zero;
                std::vector<Entity*> parts = { tire };
                tire->GetDescendants(&parts);
                for (Entity* part : parts)
                {
                    Render* render = part->GetComponent<Render>();
                    if (!render) continue;

                    math::Matrix local = part->GetLocalMatrix();
                    for (Entity* p = part->GetParent(); p != root; p = p->GetParent())
                        local = local * p->GetLocalMatrix();
                    const math::BoundingBox box = render->GetBoundingBoxMesh() * local;
                    if (bounds == math::BoundingBox::Zero) bounds = box;
                    else bounds.Merge(box);
                }
                const float radius = bounds.GetExtents().y;
                if (std::isfinite(radius) && radius > 0.01f && bounds.GetCenter().IsFinite())
                    spots.push_back({ bounds.GetCenter(), radius });
            }
            return spots;
        }

        math::Vector3 wheel_position(car::Simulation& simulation, int index)
        {
            const auto offset = simulation.get_wheel_offset(index);
            return { offset.x, offset.y, offset.z };
        }

        void place_wheel(CarPhysics& vehicle, Entity* wheel, int index)
        {
            auto& simulation = *vehicle.GetVehicleSimulation();
            const auto& config = simulation.get_config();
            vehicle.ScaleWheelEntityToDimensions(wheel, config.wheel_radius_for(index), config.wheel_width_for(index));
            wheel->SetPositionLocal(wheel_position(simulation, index));
            wheel->SetRotationLocal(index % 2 ? math::Quaternion::FromAxisAngle(math::Vector3::Up, math::pi) : math::Quaternion::Identity);
        }

        void fit_body(Entity* body, const car::car_definition& definition, Physics* physics, const std::vector<Entity*>& hidden)
        {
            if (definition.body_fit_axle)
            {
                auto& simulation = *CarPhysics::Get(*physics).GetVehicleSimulation();
                const auto front = (wheel_position(simulation, car::front_left) + wheel_position(simulation, car::front_right)) * 0.5f;
                const auto rear  = (wheel_position(simulation, car::rear_left) + wheel_position(simulation, car::rear_right)) * 0.5f;
                math::Vector3 position = (front + rear) * 0.5f;
                math::Quaternion rotation = math::Quaternion::FromAxisAngle(math::Vector3::Up, definition.body_yaw * math::deg_to_rad);
                float scale = definition.body_scale;

                // An imported shell may have its own origin, pitch and units. Fit its
                // arches to the preset axles, keeping the simulation's track and tires.
                auto spots = measure_tires(body, hidden);
                if (!definition.body_is_placeholder && spots.size() == car::wheel_count)
                {
                    for (auto& spot : spots) spot.position_local = rotation * spot.position_local;
                    std::sort(spots.begin(), spots.end(), [](const WheelSpot& a, const WheelSpot& b) { return a.position_local.z > b.position_local.z; });
                    const auto nose = (spots[0].position_local + spots[1].position_local) * 0.5f;
                    const auto tail = (spots[2].position_local + spots[3].position_local) * 0.5f;
                    if (nose.z - tail.z > 0.01f)
                    {
                        const auto align = math::Quaternion::FromRotation(nose - tail, front - rear);
                        scale = (front - rear).Length() / (nose - tail).Length();
                        position -= align * ((nose + tail) * (0.5f * scale));
                        rotation = align * rotation;
                    }
                }
                body->SetPositionLocal(position);
                body->SetRotationLocal(rotation);
                body->SetScaleLocal(scale);
                return;
            }

            body->SetPositionLocal(math::Vector3(0.0f, get_body_visual_offset_y(definition, physics), 0.07f));
            body->SetRotationLocal(math::Quaternion::FromAxisAngle(math::Vector3::Right, math::pi * 0.5f));
            body->SetScaleLocal(1.1f);
        }

        math::Vector3 to_vector(const float* values)
        {
            return math::Vector3(values[0], values[1], values[2]);
        }

        enum class CarMaterialSlot
        {
            Unknown,
            BodyPaint,
            CarbonTrim,
            TireRubber,
            RimMetal,
            HeadlightLens,
            TaillightLens,
            MainGlass,
            MirrorGlass,
            EngineMetal,
            BrakeDisc,
            InteriorLeather,
            BlackTrim,
            EmissiveRedLight,
            EmissiveWhiteLight
        };

        bool contains(const std::string& value, const char* token)
        {
            return value.find(token) != std::string::npos;
        }

        MaterialPaintPreset parse_paint_preset(const char* value)
        {
            const std::string preset = to_lower_copy(value ? value : "");

            if (preset == "gloss_solid" || preset == "gloss solid" || preset == "solid")
            {
                return MaterialPaintPreset::GlossSolid;
            }

            if (preset == "metallic")
            {
                return MaterialPaintPreset::Metallic;
            }

            if (preset == "satin")
            {
                return MaterialPaintPreset::Satin;
            }

            if (preset == "matte")
            {
                return MaterialPaintPreset::Matte;
            }

            if (preset == "pearl")
            {
                return MaterialPaintPreset::Pearl;
            }

            if (preset == "chameleon")
            {
                return MaterialPaintPreset::Chameleon;
            }

            return MaterialPaintPreset::Metallic;
        }

        void tag_wheel(Entity* wheel, bool is_front, bool is_left)
        {
            wheel->AddTag("wheel");
            wheel->AddTag(is_front ? "wheel_front" : "wheel_rear");
            wheel->AddTag(is_left ? "wheel_left" : "wheel_right");
        }

        // scales prop wheels without a physics component
        void scale_wheel_to_radius(Entity* wheel_entity, float target_radius)
        {
            Render* render = wheel_entity->GetComponent<Render>();
            if (!render || !std::isfinite(target_radius) || target_radius <= 0.0f)
            {
                return;
            }

            const math::Vector3 extents  = render->GetBoundingBoxMesh().GetExtents();
            const float measured_radius  = std::max({ extents.x, extents.y, extents.z });
            if (!std::isfinite(measured_radius) || measured_radius <= 1e-5f)
            {
                return;
            }

            wheel_entity->SetScaleLocal(math::Vector3(target_radius / measured_radius));
        }

        std::string resolve_car_file(const std::string& file)
        {
            const std::string relative = file.empty() ? Car::GetDefaultFile() : file;

            // paths in world files are relative to the world file directory
            const std::string& world_path = World::GetFilePath();
            if (!world_path.empty())
            {
                const std::string candidate = FileSystem::GetDirectoryFromFilePath(world_path) + relative;
                if (FileSystem::Exists(candidate))
                {
                    return candidate;
                }
            }

            // fall back to the path as given, relative to the working directory
            return relative;
        }

        std::string get_material_context(Entity* entity, Render* render)
        {
            std::string context;
            for (Entity* current = entity; current != nullptr; current = current->GetParent())
            {
                context += " ";
                context += to_lower_copy(current->GetObjectName());
            }

            if (render)
            {
                context += " ";
                context += to_lower_copy(render->GetMaterialName());
            }

            return context;
        }

        CarMaterialSlot resolve_car_material_slot(Entity* entity, Render* render)
        {
            const std::string context = get_material_context(entity, render);
            const std::string part = to_lower_copy(entity->GetObjectName());

            // The scanned lamp buckets have unrelated exporter names on the two sides.
            // Both sit behind the clear covers, with separate meshes for the LEDs.
            if (contains(context, "laferrari") && (contains(context, "laferrari_black.005_") ||
                contains(context, "laferrari_wireframe_color_0x1c59b13_")))
                return CarMaterialSlot::EngineMetal;

            if (contains(context, "car_paint") || contains(context, "body"))
            {
                return CarMaterialSlot::BodyPaint;
            }

            if (contains(context, "carbon"))
            {
                return CarMaterialSlot::CarbonTrim;
            }

            if ((part == "object_129") || (part == "object_144") || (part == "object_159") || (part == "object_174"))
            {
                return CarMaterialSlot::BrakeDisc;
            }

            // the body has its own "rim" mesh, the piping along the seat edges, only the wheel rims are chrome
            if ((part == "object_180") || (part == "object_150") || (contains(context, "rim") && contains(context, "tire")))
            {
                return CarMaterialSlot::RimMetal;
            }

            if (contains(context, "tire"))
            {
                return CarMaterialSlot::TireRubber;
            }

            // the red mirrored cups behind the round tail lamps reflect the lamps, they do not emit
            if (contains(context, "rear headlights") || contains(context, "rear_headlights"))
            {
                return CarMaterialSlot::Unknown;
            }

            if (contains(context, "red_light") || contains(context, "tail_lights") || contains(context, "run_lights"))
            {
                return CarMaterialSlot::EmissiveRedLight;
            }

            // the high mounted stop lamp, the source authors it white
            if ((contains(context, "break lights") || contains(context, "break_lights")) && !contains(context, "glass"))
            {
                return CarMaterialSlot::EmissiveRedLight;
            }

            if ((contains(context, "rear") || contains(context, "tail") || contains(context, "break") || contains(context, "breake")) && contains(context, "headlight"))
            {
                return CarMaterialSlot::EmissiveRedLight;
            }

            if (contains(context, "headlight") && !contains(context, "glass"))
            {
                return CarMaterialSlot::EmissiveWhiteLight;
            }

            if (contains(context, "glass") || contains(context, "glasses"))
            {
                if (contains(context, "break") || contains(context, "breake") || contains(context, "tail") || contains(context, "rear") || contains(context, "red"))
                {
                    return CarMaterialSlot::TaillightLens;
                }

                if (contains(context, "head"))
                {
                    return CarMaterialSlot::HeadlightLens;
                }

                return CarMaterialSlot::MainGlass;
            }

            if ((part == "object_58"))
            {
                return CarMaterialSlot::MainGlass;
            }

            if ((part == "object_98") || contains(context, "int_mirror") || contains(context, "int mirror"))
            {
                return CarMaterialSlot::MirrorGlass;
            }

            if (contains(context, "chrome") || contains(context, "chrom") || contains(context, "seats_nuts"))
            {
                return CarMaterialSlot::RimMetal;
            }

            if ((part == "object_14") || contains(context, "engine") || contains(context, "disk"))
            {
                return CarMaterialSlot::EngineMetal;
            }

            if ((part == "object_90") || contains(context, "leather") || contains(context, "interior"))
            {
                return CarMaterialSlot::InteriorLeather;
            }

            if (contains(context, "black") || contains(context, "under") || contains(context, "viper") || contains(context, "wiper"))
            {
                return CarMaterialSlot::BlackTrim;
            }

            return CarMaterialSlot::Unknown;
        }

        using CarMaterialClones =
            std::map<
                std::pair<Material*, std::string>,
                std::shared_ptr<Material>
            >;

        std::shared_ptr<Material> clone_car_material(
            Entity* car_entity,
            Render* render,
            const char* slot_name,
            CarMaterialClones& clones
        )
        {
            Material* source = render ? render->GetMaterial() : nullptr;
            if (!source)
            {
                return nullptr;
            }

            const auto key = std::make_pair(
                source,
                std::string(slot_name)
            );
            const auto existing = clones.find(key);
            if (existing != clones.end())
            {
                render->SetMaterial(existing->second);
                return existing->second;
            }

            const std::string resource_name =
                "car_" +
                std::to_string(car_entity->GetObjectId()) +
                "_" +
                std::to_string(source->GetObjectId()) +
                "_" +
                slot_name +
                std::string(EXTENSION_MATERIAL);
            std::shared_ptr<Material> material = source->Clone(resource_name);
            material->SetPersistent(false);
            render->SetMaterial(material);
            clones.emplace(key, material);
            return material;
        }

    }

    std::string Car::GetDefaultFile()
    {
        const std::string preset = "cars/ferrari_laferrari/ferrari_laferrari.car";
        return World::ResolveResourcePath(preset, "models/" + preset);
    }

    Car* Car::Create(const Config& config)
    {
        SP_PROFILE_CPU();
        // the .car file is the single source of truth for the car
        const ::car::car_definition* definition = ::car::load_car_file(config.car_file);
        if (!definition)
        {
            SP_LOG_ERROR("failed to load car file: %s", config.car_file.c_str());
            return nullptr;
        }

        // register sibling car files so the hud preset selector can switch between them
        ::car::load_car_directory(FileSystem::GetDirectoryFromFilePath(config.car_file));

        Car* car = new Car();
        car->m_definition     = definition;
        car->m_show_telemetry = config.show_telemetry;
        car->m_dyno = config.dyno;
        car->m_is_drivable    = config.drivable;
        car->m_paint_preset   = config.paint_preset;
        car->m_paint_color    = config.paint_color;
        car->m_customize_materials = config.customize_materials;
        car->m_paint_picker   = config.paint_picker;
        if (!config.paint_name.empty())
        {
            const std::string wanted = to_lower_copy(config.paint_name);
            for (int i = 0; i < car_paints::palette_count; i++)
            {
                if (to_lower_copy(car_paints::palette[i].name) == wanted)
                {
                    car->m_paint_index = i;
                    break;
                }
            }

            if (car->m_paint_index < 0)
            {
                SP_LOG_WARNING("unknown car paint '%s', keeping paint_preset and paint_color", config.paint_name.c_str());
            }
        }

        if (!config.paint_finish.empty())
        {
            const std::string wanted = to_lower_copy(config.paint_finish);
            for (int i = 0; i < car_paints::finish_count; i++)
            {
                if (to_lower_copy(car_paints::finishes[i].name) == wanted)
                {
                    car->m_paint_finish = i;
                    break;
                }
            }
        }

        if (config.drivable)
        {
            // create vehicle entity with physics
            car->m_vehicle_entity = World::CreateEntity();
            car->m_vehicle_entity->SetObjectName("vehicle");
            car->m_vehicle_entity->SetPosition(config.position);
            car->m_vehicle_entity->AddTag("car");

            Physics* physics = car->m_vehicle_entity->AddComponent<Physics>();
            physics->SetStatic(false);
            physics->SetMass(definition->performance.mass > 0.0f ? definition->performance.mass : 1500.0f);
            CarPhysics::Get(*physics).SetVehiclePreset(definition->performance);
            CarPhysics::Get(*physics).SetVehicleSimMode(config.vehicle_sim_mode);
            physics->SetBodyType(BodyType::Custom);
            CarPhysics::Get(*physics).SetCar(car);  // car ticks automatically through entity system

            car->CreateDrivableModel(physics, false);
            car->CreateAudioSources(car->m_vehicle_entity);

            // skid marks are defined in the world as a prefab override on the vehicle, not added here

            // camera follow enters the car when play mode starts
            car->m_camera_follows = config.camera_follows;

        }
        else
        {
            // display cars keep the same visual hierarchy without vehicle physics
            car->m_vehicle_entity = World::CreateEntity();
            car->m_vehicle_entity->SetObjectName("vehicle");
            car->m_vehicle_entity->SetPosition(config.position);
            car->m_vehicle_entity->AddTag("car");

            std::vector<Entity*> baked_wheel_entities;
            car->m_body_entity = car->CreateBody(&baked_wheel_entities);
            if (car->m_body_entity)
            {
                car->m_body_entity->SetParent(car->m_vehicle_entity);
                car->m_body_entity->SetPositionLocal(math::Vector3::Zero);
                car->BindBodyParts();
            }

            // spawn real wheel entities where the baked in tires were
            car->CreatePropWheels(car->m_vehicle_entity, baked_wheel_entities);

            if (config.static_physics && car->m_body_entity)
            {
                std::vector<Entity*> car_parts;
                car->m_body_entity->GetDescendants(&car_parts);
                for (Entity* car_part : car_parts)
                {
                    if (car_part->GetComponent<Render>())
                    {
                        Physics* physics_body = car_part->AddComponent<Physics>();
                        physics_body->SetKinematic(true);
                        physics_body->SetBodyType(BodyType::Mesh);
                    }
                }
            }

            car->CreateAudioSources(car->m_vehicle_entity);
        }

        {
            std::lock_guard<std::mutex> lock(car_list_mutex);
            s_cars.push_back(car);
        }
        return car;
    }

    void Car::RegisterPrefabs()
    {
        Prefab::Register("car", Car::CreatePrefab);
    }

    Entity* Car::CreatePrefab(pugi::xml_node& node, Entity* parent)
    {
        Config config;
        config.position       = parent ? parent->GetPosition() : math::Vector3::Zero;
        config.car_file       = resolve_car_file(node.attribute("file").as_string(""));
        config.drivable       = node.attribute("drivable").as_bool(false);
        config.static_physics = node.attribute("static_physics").as_bool(false);
        config.show_telemetry = node.attribute("telemetry").as_bool(false);
        config.dyno           = node.attribute("dyno").as_bool(false);
        config.camera_follows = node.attribute("camera_follows").as_bool(false);
        config.customize_materials = node.attribute("customize_materials").as_bool(true);
        config.paint_preset   = parse_paint_preset(node.attribute("paint_preset").as_string("metallic"));
        config.paint_color.r  = node.attribute("paint_color_r").as_float(config.paint_color.r);
        config.paint_color.g  = node.attribute("paint_color_g").as_float(config.paint_color.g);
        config.paint_color.b  = node.attribute("paint_color_b").as_float(config.paint_color.b);
        config.paint_color.a  = node.attribute("paint_color_a").as_float(config.paint_color.a);
        config.paint_name     = node.attribute("paint").as_string("");
        config.paint_picker   = node.attribute("paint_picker").as_bool(false);
        config.paint_finish   = node.attribute("paint_finish").as_string("");

        Car* car = Create(config);
        if (car && parent)
        {
            Entity* root = car->GetRootEntity();
            if (root)
            {
                root->SetParent(parent);
                root->SetPositionLocal(math::Vector3::Zero);
            }
        }
        return car ? car->GetRootEntity() : nullptr;
    }

    void Car::ShutdownAll()
    {
        std::lock_guard<std::mutex> lock(car_list_mutex);
        for (Car* car : s_cars)
        {
            if (car->m_vehicle_entity)
            {
                if (Physics* physics = car->m_vehicle_entity->GetComponent<Physics>())
                {
                    CarPhysics::Get(*physics).SetCar(nullptr);
                }
            }
            car->m_vehicle_entity = nullptr;
            car->m_body_entity    = nullptr;
            car->m_window_entity  = nullptr;
            delete car;
        }
        s_cars.clear();
        s_spectated = nullptr;

        default_camera = nullptr;

        // stop any vibration
        Input::GamepadStopFeedback();
        Input::DisableSteeringWheelFeedback();
    }

    std::vector<Car*> Car::GetAll()
    {
        std::lock_guard<std::mutex> lock(car_list_mutex);
        return s_cars;
    }

    void Car::SetVehicleSimMode(VehicleSimMode mode)
    {
        if (!m_vehicle_entity)
        {
            return;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            CarPhysics::Get(*physics).SetVehicleSimMode(mode);
        }
    }

    VehicleSimMode Car::GetVehicleSimMode() const
    {
        if (!m_vehicle_entity)
        {
            return VehicleSimMode::Full;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            return CarPhysics::Get(*physics).GetVehicleSimMode();
        }
        return VehicleSimMode::Full;
    }

    static void set_entity_tree_transient(Entity* entity, const bool transient)
    {
        if (!entity)
        {
            return;
        }

        entity->SetTransient(transient);
        std::vector<Entity*> descendants;
        entity->GetDescendants(&descendants);
        for (Entity* descendant : descendants)
        {
            if (descendant)
            {
                descendant->SetTransient(transient);
            }
        }
    }

    static void mark_entity_tree_transient(Entity* entity)
    {
        set_entity_tree_transient(entity, true);
    }

    void Car::HideModelTemplate(Mesh* mesh)
    {
        // cars are clones of it, the original would stand at the world origin and end up in the world file
        if (Entity* root = mesh ? mesh->GetRootEntity() : nullptr)
        {
            root->SetActive(false);
            set_entity_tree_transient(root, true);
        }
    }

    void Car::ClearBodyRenderStates(bool restore)
    {
        if (restore)
        {
            for (const BodyRenderState& state : m_body_render_states)
            {
                if (Entity* entity = World::GetEntityById(state.entity_id))
                {
                    entity->SetActive(state.active);
                }
            }
        }

        m_body_render_states.clear();
    }

    void Car::PrepareForPlayStop()
    {
        if (m_is_occupied)
            PhysicsWorld::RemoveCollisionInterest(this);
        if (m_is_occupied)
        {
            Input::GamepadStopFeedback();
            Input::DisableSteeringWheelFeedback();
        }
        m_haptic_initialized = false;
        if (m_visualization_preset != CarVisualizationPreset::Full)
        {
            SetVisualizationPreset(CarVisualizationPreset::Full);
        }
        else
        {
            ClearBodyRenderStates(false);
        }
    }

    void Car::ApplySkeletonBodyVisibility()
    {
        ClearPhysicsMeshes();
        ClearBodyRenderStates(true);

        // physics views hide the painted mesh; collision hulls remain a separate overlay
        if (
            m_visualization_preset == CarVisualizationPreset::Full ||
            !m_vehicle_entity
        )
        {
            return;
        }

        // deactivate roots, GetActive walks parents so every painted mesh under them is skipped
        auto hide_entity = [this](Entity* entity)
        {
            if (!entity)
            {
                return;
            }

            const uint64_t id = entity->GetObjectId();
            for (const BodyRenderState& state : m_body_render_states)
            {
                if (state.entity_id == id)
                {
                    entity->SetActive(false);
                    return;
                }
            }

            m_body_render_states.push_back({ id, entity->IsActive() });
            entity->SetActive(false);
        };

        hide_entity(m_body_entity);

        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            for (int i = 0; i < 4; i++)
            {
                hide_entity(
                    CarPhysics::Get(*physics).GetWheelEntity(static_cast<WheelIndex>(i))
                );
            }
        }

        // any other render meshes attached to the vehicle root
        std::vector<Entity*> descendants;
        m_vehicle_entity->GetDescendants(&descendants);
        for (Entity* entity : descendants)
        {
            if (
                entity &&
                entity->IsActive() &&
                entity->GetComponent<Render>()
            )
            {
                hide_entity(entity);
            }
        }
    }

    void Car::SetVisualizationPreset(CarVisualizationPreset preset)
    {
        if (m_visualization_preset == preset) return;
        m_visualization_preset = preset;
        if (IsViewed() && (m_current_view == CarView::Hood || m_current_view == CarView::Interior))
            ConfigureCameraForView();
        ApplySkeletonBodyVisibility();
    }

    void Car::SetSkeletonShowCollision(bool show)
    {
        m_skeleton_show_collision = show;
    }

    void Car::LoadDefinition(const car::car_definition* definition)
    {
        if (!definition || definition == m_definition || !m_vehicle_entity)
        {
            return;
        }

        Physics* physics = m_vehicle_entity->GetComponent<Physics>();
        if (!physics)
        {
            return;
        }

        const CarVisualizationPreset visualization_preset = m_visualization_preset;
        if (visualization_preset != CarVisualizationPreset::Full)
        {
            SetVisualizationPreset(CarVisualizationPreset::Full);
        }

        // The hood and cockpit cameras are children of the retiring mesh.
        if (IsViewed())
        {
            if (Entity* camera = FindCameraEntity(); camera && camera->GetParent() == m_body_entity)
                camera->SetParent(m_vehicle_entity);
        }
        if (m_surface_effects) m_surface_effects->Tick(m_vehicle_entity, 0.0f, false);

        // drop cached body pointers before destroying the mesh, restore would uaf
        ClearBodyRenderStates(false);

        const math::Vector3 current_position = m_vehicle_entity->GetPosition();
        const math::Quaternion current_rotation = m_vehicle_entity->GetRotation();
        float ground_height = current_position.y - get_car_lower_extent(m_definition->performance);
        bool has_ground_contact = false;
        for (int i = 0; i < ::car::wheel_count; i++)
        {
            const math::Vector3 contact_point = CarPhysics::Get(*physics).GetWheelContactPoint(static_cast<WheelIndex>(i));
            if (CarPhysics::Get(*physics).IsWheelGrounded(static_cast<WheelIndex>(i)) && std::isfinite(contact_point.y))
            {
                ground_height = has_ground_contact ? std::max(ground_height, contact_point.y) : contact_point.y;
                has_ground_contact = true;
            }
        }
        const float target_height = ground_height + get_car_lower_extent(definition->performance) + car_spawn_margin;
        // A secured car cannot settle after the road spawn's one-metre safety lift.
        // Preserve the stand's tire contact height when swapping vehicle geometry.
        const auto wheel_extent = [](const car::car_preset& p)
        {
            return p.suspension_height + std::max(p.front_wheel_radius, p.rear_wheel_radius);
        };
        const float dyno_height = current_position.y - wheel_extent(m_definition->performance) + wheel_extent(definition->performance);
        const math::Vector3 target_position(current_position.x, m_dyno ? dyno_height : std::max(current_position.y, target_height), current_position.z);
        const math::Quaternion target_rotation = math::Quaternion::FromEulerAngles(0.0f, current_rotation.Yaw(), 0.0f);
        physics->SetBodyTransform(target_position, target_rotation, false);

        if (m_body_entity)
        {
            // The replacement owns the entire visual tree. PlaySession must
            // not deserialize a second copy of the retired model on Stop.
            mark_entity_tree_transient(m_body_entity);
            m_body_entity->SetActive(false);
            World::RemoveEntity(m_body_entity);
        }

        m_body_entity   = nullptr;
        m_window_entity = nullptr;
        m_definition    = definition;
        CarPhysics::Get(*physics).SetVehiclePreset(definition->performance);
        CreateDrivableModel(physics, true);
        CarPhysics::Get(*physics).SyncWheelOffsetsFromEntities();

        if (IsViewed() && m_body_entity) ConfigureCameraForView();
        if (visualization_preset != CarVisualizationPreset::Full)
        {
            SetVisualizationPreset(visualization_preset);
        }
    }

    Car::~Car()
    {
        if (m_is_occupied)
            PhysicsWorld::RemoveCollisionInterest(this);
    }

    void Car::SetAiDriver(std::unique_ptr<AiDriver> driver)
    {
        if (m_ai_driver)
        {
            m_ai_driver->Release();
        }
        m_ai_driver = std::move(driver);
        if (m_ai_driver)
        {
            m_ai_driver->Possess(this);
        }
    }

    void Car::Destroy()
    {
        // the car goes with the driver, nothing to hand back
        m_ai_driver.reset();
        if (m_is_occupied)
        {
            Exit();
        }
        // the camera can hang off this car's body, hand it back before the hierarchy goes
        StopSpectating();

        {
            std::lock_guard<std::mutex> lock(car_list_mutex);
            auto it = std::find(s_cars.begin(), s_cars.end(), this);
            if (it != s_cars.end())
            {
                s_cars.erase(it);
            }
        }

        if (m_vehicle_entity)
        {
            if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
            {
                CarPhysics::Get(*physics).SetCar(nullptr);
            }
            World::RemoveEntity(m_vehicle_entity);
        }
        else if (m_body_entity)
        {
            World::RemoveEntity(m_body_entity);
        }

        delete this;
    }

    void Car::SetHeadlights(CarHeadlights mode)
    {
        m_headlights = mode;
        m_rear_lamps = mode != CarHeadlights::Off;
        SwitchLamps();
    }

    void Car::CycleHeadlights()
    {
        SetHeadlights(static_cast<CarHeadlights>((static_cast<uint8_t>(m_headlights) + 1) % 3));
    }

    bool Car::HasLights() const
    {
        return m_vehicle_entity && (m_vehicle_entity->GetChildByName("headlight_left") || m_vehicle_entity->GetChildByName("headlight_right"));
    }

    bool Car::IsPlayerInRange() const
    {
        Entity* car_reference = m_vehicle_entity ? m_vehicle_entity : m_body_entity;
        if (!default_camera || !car_reference)
        {
            return false;
        }

        const math::Vector3 player_position = default_camera->GetPosition();
        const math::BoundingBox aabb        = GetCarAABB();
        const math::Vector3 aabb_min        = aabb.GetMin();
        const math::Vector3 aabb_max        = aabb.GetMax();

        // no renderable bounds, fall back to the car origin
        if (aabb.IsInfinite() || aabb_min.x > aabb_max.x)
        {
            return (player_position - car_reference->GetPosition()).Length() <= car_enter_reach;
        }

        // distance to the closest point on the car bounds, so a long car is not harder to enter than a short one
        const math::Vector3 closest_point = math::Vector3(
            std::clamp(player_position.x, aabb_min.x, aabb_max.x),
            std::clamp(player_position.y, aabb_min.y, aabb_max.y),
            std::clamp(player_position.z, aabb_min.z, aabb_max.z)
        );

        return (player_position - closest_point).Length() <= car_enter_reach;
    }

    void Car::Enter()
    {
        if (m_is_occupied || !m_is_drivable || m_externally_controlled)
        {
            return;
        }

        if (s_spectated)
        {
            s_spectated->StopSpectating();
        }

        for (Car* car : GetAll())
        {
            if (car && car != this && car->IsOccupied())
            {
                car->Exit();
            }
        }

        m_is_occupied = true;
        PhysicsWorld::SetCollisionInterest(this, GetRootEntity()->GetPosition(), Physics::activation_distance);
        m_haptic_initialized = false;
        m_haptic_left = m_haptic_right = m_haptic_shift = 0.0f;
        m_chase_camera = {};

        // disable player physics controller so it doesn't interfere with driving
        if (default_camera)
        {
            if (Physics* controller = default_camera->GetComponent<Physics>())
            {
                controller->SetEnabled(false);
            }
        }

        ConfigureCameraForView();

        // play door sound
        if (Entity* sound_door = m_vehicle_entity ? m_vehicle_entity->GetChildByName("sound_door") : nullptr)
        {
            if (AudioSource* audio = sound_door->GetComponent<AudioSource>())
            {
                audio->PlayClip();
            }
        }
    }

    void Car::Exit(bool position_player)
    {
        if (!m_is_occupied)
        {
            return;
        }

        PhysicsWorld::RemoveCollisionInterest(this);
        m_is_occupied = false;
        m_externally_controlled = false;
        m_camera_scripted = false;
        m_enter_requested = false;
        m_exit_requested  = false;
        if (m_vehicle_entity)
        {
            if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
                if (auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation()) simulation->set_nitrous(false);
        }
        m_chase_camera = {};
        // the synth is shared, the next car to be entered has to push its own spec
        m_engine_sound_configured = false;
        m_engine_sound_cranking = false;

        // restore mouse cursor if orbit was active
        if (m_orbit_mouse_active)
        {
            Input::SetMousePosition(m_orbit_mouse_last_position);
            if (!Window::IsFullScreen())
            {
                Input::SetMouseCursorVisible(true);
            }
            m_orbit_mouse_active = false;
        }

        // stop the car: clear all inputs and apply handbrake
        if (m_vehicle_entity)
        {
            if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
            {
                CarPhysics::Get(*physics).SetVehicleThrottle(0.0f);
                CarPhysics::Get(*physics).SetVehicleBrake(0.0f);
                CarPhysics::Get(*physics).SetVehicleSteering(0.0f);
                CarPhysics::Get(*physics).SetVehicleHandbrake(1.0f);
            }
        }

        Entity* camera = FindCameraEntity();

        if (camera && default_camera)
        {
            if (Camera* component = camera->GetComponent<Camera>())
            {
                CameraController::Get(*component).ResetFpsMotion();
                component->SetFovHorizontalDeg(car_camera::base_fov_deg);
            }
            camera->SetParent(default_camera);
            camera->SetRotationLocal(math::Quaternion::Identity);
        }

        // re-enable player physics controller
        if (default_camera)
        {
            if (Physics* controller = default_camera->GetComponent<Physics>())
            {
                controller->SetEnabled(true);
            }
        }

        // position player at the driver's door (left side of car) as if they were riding all along
        if (default_camera && position_player)
        {
            // use vehicle entity for position, fall back to body entity
            Entity* car_ref = m_vehicle_entity ? m_vehicle_entity : m_body_entity;
            if (car_ref)
            {
                // get car's world transform for proper orientation
                math::Vector3 car_position = car_ref->GetPosition();
                math::Vector3 car_left     = car_ref->GetLeft();
                math::Vector3 car_forward  = car_ref->GetForward();

                // offset to driver's door: slightly left and forward (door is roughly at front half of car)
                const float door_side_offset    = 1.8f; // distance from car center to door
                const float door_forward_offset = 0.3f; // slightly forward toward front seat area
                const float ground_offset       = 0.1f; // small offset above ground

                math::Vector3 exit_position = car_position 
                                            + car_left * door_side_offset 
                                            + car_forward * door_forward_offset
                                            + math::Vector3::Up * ground_offset;

                // teleport the physics body first (this is the authoritative position)
                Physics* controller = default_camera->GetComponent<Physics>();
                if (controller)
                {
                    controller->SetBodyTransform(exit_position, math::Quaternion::Identity);
                }

                // also set entity position directly as fallback
                default_camera->SetPosition(exit_position);

                // reset camera local position to top of controller
                if (camera && controller)
                {
                    camera->SetPositionLocal(controller->GetControllerTopLocal());
                }
            }
        }

        StopSounds();

        // play door sound
        if (
            position_player &&
            m_vehicle_entity
        )
        {
            if (
                Entity* sound_door =
                    m_vehicle_entity->GetChildByName(
                        "sound_door"
                    )
            )
            {
                if (
                    AudioSource* audio =
                        sound_door->GetComponent<AudioSource>()
                )
                {
                    audio->PlayClip();
                }
            }
        }

        // show window when outside; physics views keep the painted mesh hidden
        if (
            m_window_entity &&
            m_visualization_preset == CarVisualizationPreset::Full
        )
        {
            m_window_entity->SetActive(true);
        }

        // stop vibration
        Input::GamepadStopFeedback();
        Input::DisableSteeringWheelFeedback();
    }

    void Car::ExitTo(const math::Vector3& eye_position, const math::Vector3& look_direction)
    {
        if (!m_is_occupied)
        {
            return;
        }

        Entity* camera = FindCameraEntity();
        Exit(false);

        if (!default_camera)
        {
            return;
        }

        // the controller's feet sit below the eye by its own height, so the first on foot frame matches the script's last
        Physics* controller           = default_camera->GetComponent<Physics>();
        const math::Vector3 eye_local = controller ? controller->GetControllerTopLocal() : math::Vector3::Zero;
        const math::Vector3 feet      = eye_position - eye_local;
        if (controller)
        {
            controller->SetBodyTransform(feet, math::Quaternion::Identity);
        }
        default_camera->SetPosition(feet);

        if (camera)
        {
            camera->SetPositionLocal(eye_local);
            // the on foot camera turns about the world up, a level look keeps it from starting rolled
            math::Vector3 look = look_direction;
            look.y             = std::clamp(look.y, -0.9f, 0.9f);
            camera->SetRotationLocal(math::Quaternion::FromLookRotation(look.Normalized(), math::Vector3::Up));
        }
    }

    Entity* Car::GetDriverAnchor(const std::string& name) const
    {
        return m_body_entity ? m_body_entity->GetDescendantByName("driver_" + name) : nullptr;
    }

    void Car::SetEntryScripted(bool scripted)
    {
        // a script claims entry every tick, only a change drops requests nobody will answer
        if (scripted == m_entry_scripted)
        {
            return;
        }
        m_entry_scripted  = scripted;
        m_enter_requested = false;
        m_exit_requested  = false;
    }

    bool Car::ConsumeEnterRequest()
    {
        const bool requested = m_enter_requested;
        m_enter_requested    = false;
        return requested;
    }

    bool Car::ConsumeExitRequest()
    {
        const bool requested = m_exit_requested;
        m_exit_requested     = false;
        return requested;
    }

    void Car::SetCameraScripted(bool scripted)
    {
        if (scripted == m_camera_scripted)
        {
            return;
        }

        if (scripted)
        {
            // the camera moves onto the body where it is, the script animates it from there in body space
            Entity* camera = FindCameraEntity();
            if (!camera || !m_body_entity)
            {
                return;
            }
            const math::Vector3 position    = camera->GetPosition();
            const math::Quaternion rotation = camera->GetRotation();
            if (Camera* component = camera->GetComponent<Camera>())
            {
                CameraController::Get(*component).ResetFpsMotion();
                component->SetFovHorizontalDeg(car_camera::base_fov_deg);
            }
            camera->SetParent(m_body_entity);
            camera->SetPosition(position);
            camera->SetRotation(rotation);
            m_camera_scripted = true;
            return;
        }

        m_camera_scripted = false;
        if (IsViewed())
        {
            ConfigureCameraForView();
        }
    }

    void Car::SetThrottle(float value)
    {
        if (!m_vehicle_entity)
        {
            return;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            CarPhysics::Get(*physics).SetVehicleThrottle(value);
        }
    }

    void Car::SetBrake(float value)
    {
        if (!m_vehicle_entity)
        {
            return;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            CarPhysics::Get(*physics).SetVehicleBrake(value);
        }
    }

    void Car::SetSteering(float value)
    {
        if (!m_vehicle_entity)
        {
            return;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            CarPhysics::Get(*physics).SetVehicleSteering(value);
        }
    }

    void Car::SetHandbrake(float value)
    {
        if (!m_vehicle_entity)
        {
            return;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            CarPhysics::Get(*physics).SetVehicleHandbrake(value);
        }
    }

    void Car::ResetToSpawn()
    {
        if (!m_vehicle_entity)
        {
            return;
        }

        Entity* owner = m_vehicle_entity->GetParent();
        CarReset* car_reset =
            owner ? owner->GetComponent<CarReset>() : nullptr;
        SpawnPoint* spawn_point =
            car_reset ? car_reset->GetSpawnPoint() : nullptr;

        if (!spawn_point)
        {
            if (!m_spawn_error_logged)
            {
                SP_LOG_ERROR(
                    "car '%s' requires a valid spawn point",
                    owner ?
                        owner->GetObjectName().c_str() :
                        m_vehicle_entity->GetObjectName().c_str()
                );
                m_spawn_error_logged = true;
            }
            return;
        }

        m_haptic_initialized = false;
        m_haptic_left = m_haptic_right = m_haptic_shift = 0.0f;
        if (m_is_occupied)
        {
            Input::GamepadStopFeedback();
            Input::DisableSteeringWheelFeedback();
        }
        spawn_point->Place(m_vehicle_entity);
        m_spawn_error_logged = false;
        m_chase_camera = {};
    }

    bool Car::CanRecover() const
    {
        if (!m_vehicle_entity || !m_is_occupied || m_externally_controlled || m_camera_scripted ||
            !Engine::IsPlayingUnpaused() || road_race::HasFinished())
            return false;

        Physics* physics = m_vehicle_entity->GetComponent<Physics>();
        auto* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        return simulation && simulation->get_body() && !simulation->dyno.mounted;
    }

    void Car::Recover()
    {
        if (!CanRecover()) return;

        {
            std::lock_guard<std::recursive_mutex> lock(PhysicsWorld::GetMutex());
            auto& simulation = *CarPhysics::Get(*m_vehicle_entity->GetComponent<Physics>()).GetVehicleSimulation();
            const auto pose = simulation.get_body_pose();
            math::Vector3 position = PhysicsWorld::ToWorldPosition({pose.p.x, pose.p.y, pose.p.z});

            // Discard roll and pitch. When balanced on the nose or tail, use the axle for heading.
            const auto nose = pose.q.getBasisVector2();
            math::Vector3 forward(nose.x, 0, nose.z);
            if (forward.LengthSquared() < 0.001f)
            {
                const auto axle = pose.q.getBasisVector0();
                forward = math::Vector3(-axle.z, 0, axle.x);
            }
            forward.Normalize();
            const auto upright = math::Quaternion::FromLookRotation(forward, math::Vector3::Up);

            // Clear all four corners on banks and curbs. Stay at the current height over a void.
            bool supported = false;
            float height = position.y;
            for (int i = 0; i < 4; ++i)
            {
                const auto wheel = simulation.get_wheel_offset(i);
                const auto origin = position + upright * math::Vector3(wheel.x, 1.0f, wheel.z);
                math::Vector3 ground;
                if (PhysicsWorld::RaycastStatic(origin, math::Vector3::Down, 100.0f, ground))
                {
                    const float clearance = ground.y + simulation.get_config().wheel_radius_for(i) - wheel.y;
                    height = supported ? std::max(height, clearance) : clearance;
                    supported = true;
                }
            }
            if (supported) position.y = height + 0.05f;
            PlaceRootAt(position, upright); // back on its wheels, but worn parts are the workshop's to mend
        }
        if (m_surface_effects) m_surface_effects->Tick(m_vehicle_entity, 0.0f, false);
        m_haptic_left = m_haptic_right = m_haptic_shift = 0.0f;
        Input::GamepadStopFeedback();
        Input::DisableSteeringWheelFeedback();
    }

    bool Car::GetSteeringGeometry(float& wheelbase, float& max_steer_angle, float& linearity) const
    {
        Physics* physics = m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
        const ::car::Simulation* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!simulation)
        {
            return false;
        }

        const ::car::car_preset& spec = simulation->get_spec();
        wheelbase       = spec.wheelbase;
        max_steer_angle = spec.max_steer_angle;
        linearity       = spec.steering_linearity;
        return true;
    }

    void Car::PlaceAt(const math::Vector3& ground_position, const math::Quaternion& rotation)
    {
        if (!m_vehicle_entity)
        {
            return;
        }

        Physics* physics = m_vehicle_entity->GetComponent<Physics>();
        if (auto* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr)
        {
            const auto ride = simulation->design_ride_pose();
            PlaceRootAt(ground_position + rotation * (math::Vector3::Up * ride.height),
                rotation * math::Quaternion::FromAxisAngle(math::Vector3::Right, ride.pitch));
            return;
        }
        PlaceRootAt(ground_position + math::Vector3::Up * GetRootHeight(), rotation);
    }

    void Car::PlaceRootAt(const math::Vector3& position, const math::Quaternion& rotation)
    {
        if (!m_vehicle_entity) return;
        m_haptic_initialized = false;
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            physics->SetBodyTransform(position, rotation);
            physics->SetLinearVelocity(math::Vector3::Zero);
            physics->SetAngularVelocity(math::Vector3::Zero);
        }
        m_vehicle_entity->SetPosition(position);
        m_vehicle_entity->SetRotation(rotation);
        if (m_is_occupied)
            PhysicsWorld::SetCollisionInterest(this, position, Physics::activation_distance);
        m_chase_camera = {};
    }

    float Car::GetRootHeight() const
    {
        if (!m_vehicle_entity)
        {
            return 0.0f;
        }
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
            if (auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation())
                return simulation->design_ride_pose().height;
        return m_definition ? get_car_lower_extent(m_definition->performance) : 0.6f;
    }

    void Car::SummonToPlayer()
    {
        if (!m_vehicle_entity || m_is_occupied)
        {
            return;
        }

        Entity* origin_entity = nullptr;
        bool from_eye = false;
        if (Engine::IsFlagSet(EngineMode::Playing) && default_camera)
        {
            origin_entity = default_camera;
        }
        else if (Camera* camera = World::GetCamera())
        {
            origin_entity = camera->GetEntity();
            from_eye = true;
        }
        if (!origin_entity)
        {
            return;
        }

        math::Vector3 forward = origin_entity->GetForward();
        forward.y = 0.0f;
        if (forward.LengthSquared() < 0.001f)
        {
            forward = math::Vector3::Forward;
        }
        forward.Normalize();

        math::Vector3 position = origin_entity->GetPosition() + forward * 4.0f;
        if (from_eye)
        {
            position.y -= 1.6f;
        }
        float lift = 0.6f;
        if (m_definition)
        {
            lift = get_car_lower_extent(m_definition->performance);
        }
        position.y += lift;

        math::Quaternion rotation = math::Quaternion::FromLookRotation(
            forward,
            math::Vector3::Up
        );

        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            physics->SetBodyTransform(position, rotation);
        }
        m_vehicle_entity->SetPosition(position);
        m_vehicle_entity->SetRotation(rotation);
        if (m_is_occupied)
            PhysicsWorld::SetCollisionInterest(this, position, Physics::activation_distance);
        m_chase_camera = {};
    }

    Car* Car::GetPlayerCar()
    {
        Car* player_car = nullptr;
        for (Car* car : GetAll())
        {
            if (!car || !car->IsDrivable())
            {
                continue;
            }

            Entity* root = car->GetRootEntity();
            Entity* owner = root ? root->GetParent() : nullptr;
            if (owner && owner->GetComponent<CarReset>())
            {
                return car;
            }
            if (!player_car)
            {
                player_car = car;
            }
        }
        return player_car;
    }

    void Car::SummonPlayerCar()
    {
        if (Car* player_car = GetPlayerCar())
        {
            player_car->SummonToPlayer();
        }
    }

    void Car::StopSounds()
    {
        m_sound_preview = SoundPreview::Off;
        // release both shared synth streams before another car can take ownership
        if (Entity* sound_engine = m_vehicle_entity ? m_vehicle_entity->GetChildByName("sound_engine") : nullptr)
        {
            if (AudioSource* audio = sound_engine->GetComponent<AudioSource>())
            {
                audio->StopSynthesis();
            }
        }
        if (Entity* sound_tire = m_vehicle_entity ? m_vehicle_entity->GetChildByName("sound_tire_squeal") : nullptr)
        {
            if (AudioSource* audio = sound_tire->GetComponent<AudioSource>())
            {
                audio->StopSynthesis();
            }
        }
        m_engine_sound_configured = false;
        m_engine_sound_cranking   = false;
    }

    Car* Car::GetViewed()
    {
        if (s_spectated)
        {
            return s_spectated;
        }
        for (Car* car : GetAll())
        {
            if (car && car->IsOccupied())
            {
                return car;
            }
        }
        return nullptr;
    }

    std::string Car::GetDisplayName() const
    {
        std::string label;
        if (Entity* root = GetRootEntity())
        {
            // drivable cars hang a generic "vehicle" entity under the named owner
            label = root->GetObjectName();
            if (label == "vehicle" && root->GetParent())
            {
                label = root->GetParent()->GetObjectName();
            }
        }
        const std::string model = m_definition ? m_definition->name : std::string("car");
        return label.empty() ? model : model + "  /  " + label;
    }

    void Car::Spectate()
    {
        if (IsSpectated() || m_is_occupied || !m_is_drivable || !m_vehicle_entity || !Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        // one view at a time: leave the driven car where it is, or stop watching the previous one
        for (Car* car : GetAll())
        {
            if (car && car->IsOccupied())
            {
                car->Exit();
            }
        }
        if (s_spectated)
        {
            s_spectated->StopSpectating();
        }

        s_spectated    = this;
        m_chase_camera = {};
        StopSounds();

        // the player stays where they stood, the controller must not walk the camera away
        if (default_camera)
        {
            if (Physics* controller = default_camera->GetComponent<Physics>())
            {
                controller->SetEnabled(false);
            }
        }

        ConfigureCameraForView();
    }

    void Car::StopSpectating()
    {
        if (!IsSpectated())
        {
            return;
        }
        Entity* camera = FindCameraEntity();
        s_spectated    = nullptr;
        m_chase_camera = {};
        StopSounds();

        if (m_orbit_mouse_active)
        {
            Input::SetMousePosition(m_orbit_mouse_last_position);
            if (!Window::IsFullScreen())
            {
                Input::SetMouseCursorVisible(true);
            }
            m_orbit_mouse_active = false;
        }

        // back into the player's head
        Physics* controller = default_camera ? default_camera->GetComponent<Physics>() : nullptr;
        if (camera && default_camera)
        {
            if (Camera* component = camera->GetComponent<Camera>())
            {
                CameraController::Get(*component).ResetFpsMotion();
                component->SetFovHorizontalDeg(car_camera::base_fov_deg);
            }
            camera->SetParent(default_camera);
            camera->SetRotationLocal(math::Quaternion::Identity);
            if (controller)
            {
                camera->SetPositionLocal(controller->GetControllerTopLocal());
            }
        }
        if (controller)
        {
            controller->SetEnabled(true);
        }
    }

    bool Car::IsCameraControlled(Entity* camera)
    {
        for (Car* car : s_cars)
        {
            if (car && car->IsViewed() && car->FindCameraEntity() == camera)
            {
                return true;
            }
        }
        return false;
    }

    bool Car::HasCockpit() const
    {
        return m_definition && m_definition->has_cockpit_eye;
    }

    void Car::CycleView()
    {
        const int view_count = static_cast<int>(CarView::Wheel) + 1;
        m_current_view = static_cast<CarView>((static_cast<int>(m_current_view) + 1) % view_count);
        // a body without a modelled cabin has nothing to sit in
        if (m_current_view == CarView::Interior && !HasCockpit())
        {
            m_current_view = CarView::Wheel;
        }
        if (IsViewed())
        {
            ConfigureCameraForView();
        }
    }

    void Car::SetView(CarView view)
    {
        m_current_view = view;
        // a car nobody looks at only remembers the view, taking the camera would steal it from the viewed car
        if (IsViewed())
        {
            ConfigureCameraForView();
        }
    }

    Entity* Car::FindCameraEntity() const
    {
        const char* name = "component_camera";

        Entity* camera = nullptr;
        if (m_body_entity)
        {
            camera = m_body_entity->GetChildByName(name);
        }
        if (!camera && m_vehicle_entity)
        {
            camera = m_vehicle_entity->GetChildByName(name);
        }
        if (!camera && default_camera)
        {
            camera = default_camera->GetChildByName(name);
        }
        // switching the view between cars can leave the camera mounted on the previous car
        if (!camera && IsViewed())
        {
            if (Camera* active = World::GetCamera())
            {
                camera = active->GetEntity();
            }
        }

        return camera;
    }

    void Car::ConfigureCameraForView()
    {
        // a script animating the way in or out owns the camera, the view applies once it lets go
        if (m_camera_scripted)
        {
            return;
        }

        Entity* camera = FindCameraEntity();
        if (!camera)
        {
            return;
        }

        if (Camera* component = camera->GetComponent<Camera>())
        {
            CameraController::Get(*component).ResetFpsMotion();
            component->SetFovHorizontalDeg(car_camera::base_fov_deg);
        }

        if (m_current_view == CarView::Chase)
        {
            if (default_camera)
            {
                camera->SetParent(default_camera);
            }
            m_chase_camera = {};
            // placed now, until the next tick it would hang where the player left his body, and whatever fades with distance, like the radio, would cut out
            TickChaseCamera();
        }
        else if (m_current_view == CarView::Hood)
        {
            camera->SetParent(m_body_entity);
            math::Quaternion camera_correction = m_body_entity->GetRotationLocal().Inverse();
            camera->SetPositionLocal(math::Vector3(0.0f, 0.8f, -1.0f));
            camera->SetRotationLocal(camera_correction);
            MountCamera(camera);
        }
        else if (m_current_view == CarView::Interior)
        {
            camera->SetParent(m_body_entity);
            // without a modelled cabin the eye falls back to roughly where a driver's head sits
            camera->SetPositionLocal(HasCockpit() ? to_vector(m_definition->cockpit_eye) : math::Vector3(0.35f, 0.5f, 0.2f));
            camera->SetRotationLocal(m_body_entity->GetRotationLocal().Inverse());
            m_interior_look_yaw   = 0.0f;
            m_interior_look_pitch = 0.0f;
            MountCamera(camera);
        }
        else
        {
            ConfigureWheelCamera(camera);
        }
    }

    void Car::ConfigureWheelCamera(Entity* camera)
    {
        if (!camera || !m_vehicle_entity)
        {
            return;
        }

        // mount on the chassis so the wheel visibly spins, steers and travels with the suspension
        camera->SetParent(m_vehicle_entity);

        // base the mount on the front left wheel rest position in vehicle local space
        math::Vector3 wheel_local = math::Vector3(-0.8f, -0.3f, 1.3f);
        if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
        {
            if (Entity* wheel = CarPhysics::Get(*physics).GetWheelEntity(WheelIndex::FrontLeft))
            {
                wheel_local = wheel->GetPositionLocal();
            }
        }

        // mount outboard, above and slightly behind the wheel, left side is toward negative x
        const float side_offset = 0.55f;
        const float up_offset   = 0.20f;
        const float back_offset = 0.80f;
        math::Vector3 camera_local = wheel_local + math::Vector3(-side_offset, up_offset, -back_offset);

        // look forward and slightly down so the wheel stays in the lower part of the frame
        math::Vector3 look_target = wheel_local + math::Vector3(0.0f, -0.1f, 2.5f);
        math::Vector3 look_dir    = (look_target - camera_local).Normalized();

        camera->SetPositionLocal(camera_local);
        camera->SetRotationLocal(math::Quaternion::FromLookRotation(look_dir, math::Vector3::Up));
        MountCamera(camera);
    }

    void Car::MountCamera(Entity* camera)
    {
        // Keep the hood and driver views live when their painted parent is hidden.
        if (m_visualization_preset != CarVisualizationPreset::Full && camera->GetParent() == m_body_entity)
        {
            const math::Vector3 position = camera->GetPosition();
            const math::Quaternion rotation = camera->GetRotation();
            camera->SetParent(m_vehicle_entity);
            camera->SetPosition(position);
            camera->SetRotation(rotation);
        }
        m_camera_mount_position = camera->GetPositionLocal();
        m_camera_mount_rotation = camera->GetRotationLocal();
        m_camera_vibration      = {};
        TickMountedCamera();
    }

    void Car::AddCameraOrbitYaw(float delta)
    {
        m_chase_camera.yaw_bias += delta;
        // wrap to keep float precision after many rotations, sin and cos give identical results
        const float two_pi = 2.0f * math::pi;
        if (m_chase_camera.yaw_bias >  math::pi)
        {
            m_chase_camera.yaw_bias -= two_pi;
        }
        if (m_chase_camera.yaw_bias < -math::pi)
        {
            m_chase_camera.yaw_bias += two_pi;
        }
    }

    void Car::AddCameraOrbitPitch(float delta)
    {
        m_chase_camera.pitch_bias += delta;
        m_chase_camera.pitch_bias = std::clamp(m_chase_camera.pitch_bias, -pitch_bias_max, pitch_bias_max);
    }

    void Car::ApplyPaint(Material* material, RHI_Texture* original_color_texture) const
    {
        if (!material)
        {
            return;
        }

        using car_paints::finish;
        const car_paints::paint* paint = (m_paint_index >= 0 && m_paint_index < car_paints::palette_count) ? &car_paints::palette[m_paint_index] : nullptr;
        const MaterialPaintPreset preset = paint ? paint->preset : m_paint_preset;
        const Color color                = m_paint_color;
        const finish paint_finish        = static_cast<finish>(std::clamp(m_paint_finish, 0, car_paints::finish_count - 1));

        // the colour at full brightness, and how far from grey it is, so chrome and carbon tint by hue but stay neutral for greys
        const float peak       = std::max({ color.r, color.g, color.b, 1e-4f });
        const float trough     = std::min({ color.r, color.g, color.b });
        const Color hue        = Color(color.r / peak, color.g / peak, color.b / peak, 1.0f);
        const float saturation = std::clamp((peak - trough) / peak, 0.0f, 1.0f);

        auto set_rgb = [material](MaterialProperty r, MaterialProperty g, MaterialProperty b, const Color& value)
        {
            material->SetPropertyRuntime(r, value.r);
            material->SetPropertyRuntime(g, value.g);
            material->SetPropertyRuntime(b, value.b);
        };
        auto mix = [](const Color& a, const Color& b, float t)
        {
            return Color(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0f);
        };
        const Color white = Color(1.0f, 1.0f, 1.0f, 1.0f);

        // only carbon swaps the colour map, every other finish gets the body's own back
        const bool carbon = paint_finish == finish::carbon;
        material->SetTexture(MaterialTextureType::Color, carbon && m_carbon_weave ? m_carbon_weave : original_color_texture, 0, false);

        switch (paint_finish)
        {
            case finish::original:
            {
                material->ApplyPaintPreset(preset, color, false);
                if (!paint)
                {
                    break;
                }

                if (paint->pr || paint->pg || paint->pb)
                {
                    set_rgb(MaterialProperty::PearlColorR, MaterialProperty::PearlColorG, MaterialProperty::PearlColorB,
                        Color(car_paints::srgb_to_linear(paint->pr), car_paints::srgb_to_linear(paint->pg), car_paints::srgb_to_linear(paint->pb), 1.0f));
                }

                // a tri-coat's tinted mid coat carries the paint's own hue, the preset's tint is red
                if (preset == MaterialPaintPreset::Candy)
                {
                    set_rgb(MaterialProperty::CoatTintR, MaterialProperty::CoatTintG, MaterialProperty::CoatTintB, hue);
                }

                material->SetPropertyRuntime(MaterialProperty::Iridescence,          paint->iridescence);
                material->SetPropertyRuntime(MaterialProperty::IridescenceThickness, paint->iridescence_thickness);
                break;
            }
            case finish::solid:     material->ApplyPaintPreset(MaterialPaintPreset::GlossSolid, color, false); break;
            case finish::metallic: material->ApplyPaintPreset(MaterialPaintPreset::Metallic,   color, false); break;
            case finish::satin:     material->ApplyPaintPreset(MaterialPaintPreset::Satin,      color, false); break;
            case finish::matte:        material->ApplyPaintPreset(MaterialPaintPreset::Matte,      color, false); break;
            case finish::pearl:
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Pearl, color, false);
                set_rgb(MaterialProperty::PearlColorR, MaterialProperty::PearlColorG, MaterialProperty::PearlColorB, mix(hue, white, 0.55f));
                break;
            }
            case finish::tricoat:
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Candy, color, false);
                set_rgb(MaterialProperty::CoatTintR, MaterialProperty::CoatTintG, MaterialProperty::CoatTintB, hue);
                break;
            }
            case finish::iridescent:
            {
                material->ApplyPaintPreset(MaterialPaintPreset::Pearl, color, false);
                set_rgb(MaterialProperty::PearlColorR, MaterialProperty::PearlColorG, MaterialProperty::PearlColorB, mix(hue, white, 0.5f));
                material->SetPropertyRuntime(MaterialProperty::Iridescence,          1.0f);
                material->SetPropertyRuntime(MaterialProperty::IridescenceThickness, paint && paint->iridescence > 0.0f ? paint->iridescence_thickness : 420.0f);
                break;
            }
            case finish::chameleon:
            {
                // the flip pigment's own teal and violet travel over the colour, a thick film adds the higher order hues
                material->ApplyPaintPreset(MaterialPaintPreset::Chameleon, color, false);
                material->SetPropertyRuntime(MaterialProperty::Iridescence,          0.65f);
                material->SetPropertyRuntime(MaterialProperty::IridescenceThickness, 760.0f);
                break;
            }
            case finish::chrome:
            {
                material->ApplySurfacePreset(MaterialSurfacePreset::Chrome, false);
                set_rgb(MaterialProperty::ColorR, MaterialProperty::ColorG, MaterialProperty::ColorB, mix(Color(0.95f, 0.94f, 0.92f, 1.0f), mix(Color(0.0f, 0.0f, 0.0f, 1.0f), hue, 0.92f), saturation * 0.85f));
                break;
            }
            case finish::carbon:
            {
                // the preset reads the weave map that was just bound to pick its albedo
                material->ApplySurfacePreset(MaterialSurfacePreset::CarbonFiber, false);
                const float tint = m_carbon_weave ? 0.6f : 0.015f;
                set_rgb(MaterialProperty::ColorR, MaterialProperty::ColorG, MaterialProperty::ColorB, mix(Color(tint, tint * 1.05f, tint * 1.1f, 1.0f), mix(Color(0.0f, 0.0f, 0.0f, 1.0f), hue, tint * 1.4f), saturation * 0.7f));
                material->SetPropertyRuntime(MaterialProperty::TextureTilingX, carbon_weave_tiling);
                material->SetPropertyRuntime(MaterialProperty::TextureTilingY, carbon_weave_tiling);
                break;
            }
            default:
            {
                material->ApplyPaintPreset(preset, color, false);
                break;
            }
        }
    }

    void Car::ApplyPaintAll()
    {
        for (size_t i = 0; i < m_paint_materials.size(); i++)
        {
            ApplyPaint(m_paint_materials[i].get(), i < m_paint_color_textures.size() ? m_paint_color_textures[i] : nullptr);
        }
    }

    void Car::SetPaint(int palette_index)
    {
        m_paint_index = (palette_index >= 0 && palette_index < car_paints::palette_count) ? palette_index : -1;
        if (m_paint_index >= 0)
        {
            const car_paints::paint& paint = car_paints::palette[m_paint_index];
            m_paint_preset = paint.preset;
            m_paint_color  = Color(car_paints::srgb_to_linear(paint.r), car_paints::srgb_to_linear(paint.g), car_paints::srgb_to_linear(paint.b), 1.0f);
        }

        ApplyPaintAll();
    }

    void Car::SetPaintFinish(int finish_index)
    {
        m_paint_finish = std::clamp(finish_index, 0, car_paints::finish_count - 1);
        ApplyPaintAll();
    }

    void Car::SetRearLamps(bool on)
    {
        m_rear_lamps = on;
        SwitchLamps();
    }

    void Car::SwitchLamps()
    {
        m_lamps_switched = true;

        // a display car has no tick to fade over, its lamps switch at once
        if (!m_lamps_ticked)
        {
            m_headlight_level = m_headlights != CarHeadlights::Off ? 1.0f : 0.0f;
            m_high_beam_level = m_headlights == CarHeadlights::High ? 1.0f : 0.0f;
            m_rear_lamp_level = m_rear_lamps ? 1.0f : 0.0f;
        }

        ApplyLamps();
    }

    bool Car::HasSwitchableLamps() const
    {
        return HasLights() || !m_lamp_white.empty() || !m_lamp_red.empty();
    }

    void Car::ApplyLamps()
    {
        // the lamp entities follow the switches through car_lights.lua, the lenses follow them here
        // a display car keeps the glow its lenses are authored with until something switches its lamps
        // the levels ease towards the switches in TickLamps, so the lenses fade with the light the lamps throw
        if (m_lamps_switched)
        {
            const float front = m_headlight_level * (lamp_gain_low_beam + (lamp_gain_high_beam - lamp_gain_low_beam) * m_high_beam_level);
            for (const LampMaterial& lamp : m_lamp_white)
            {
                lamp.material->SetPropertyRuntime(MaterialProperty::EmissiveFromAlbedo, lamp.emission * front);
            }
        }

        // The simplified cars use exposed emissive faces, with no cover
        // glass. Keep the stop lamp red beside a flashing amber indicator.
        const float stop_gain = m_externally_controlled && GetVehicleSimMode() == VehicleSimMode::Cheap ? 12.0f : lamp_gain_stop;
        for (const LampMaterial& lamp : m_lamp_red)
        {
            float position = lamp.emission;
            if (m_lamps_switched)
            {
                position = lamp.stop_only ? 0.0f : lamp.emission * lamp_gain_position * m_rear_lamp_level;
            }
            const float stop = lamp.emission * stop_gain * m_stop_lamp;
            lamp.material->SetPropertyRuntime(MaterialProperty::EmissiveFromAlbedo, std::max(position, stop));
        }
    }

    void Car::TickLamps(float delta_time, float brake, bool abs_active)
    {
        // a car that ticks owns its lamps from the start, switched off means dark lenses, only display cars keep the authored glow
        bool moving      = !m_lamps_switched;
        m_lamps_ticked   = true;
        m_lamps_switched = true;
        const float dt   = std::clamp(delta_time, 0.0f, 0.1f);

        // the stop lamps follow the brake pedal, a stop hard enough to wake the abs flashes them like an emergency stop signal
        if (m_is_drivable && (Engine::IsFlagSet(EngineMode::Playing) || m_externally_controlled))
        {
            // a paused car holds what the pedal last asked for
            if (!Engine::IsFlagSet(EngineMode::Paused))
            {
                const bool braking = brake > stop_lamp_pedal_threshold;
                m_stop_flash_hold  = (braking && abs_active) ? stop_lamp_flash_hold : std::max(m_stop_flash_hold - dt, 0.0f);
                if (braking && m_stop_flash_hold > 0.0f)
                {
                    m_stop_flash_phase = fmodf(m_stop_flash_phase + dt * stop_lamp_flash_hz, 1.0f);
                    m_stop_target      = m_stop_flash_phase < 0.5f ? 1.0f : stop_lamp_flash_dim;
                }
                else
                {
                    m_stop_flash_phase = 0.0f;
                    m_stop_target      = braking ? 1.0f : 0.0f;
                }
            }
        }
        else
        {
            m_stop_target      = 0.0f;
            m_stop_flash_hold  = 0.0f;
            m_stop_flash_phase = 0.0f;
        }

        // no lamp answers its switch at once, the levels ease there and the lenses and car_lights.lua follow them
        moving |= approach_lamp_level(m_headlight_level, m_headlights != CarHeadlights::Off ? 1.0f : 0.0f, lamp_rise_headlight, lamp_fall_headlight, dt);
        moving |= approach_lamp_level(m_high_beam_level, m_headlights == CarHeadlights::High ? 1.0f : 0.0f, lamp_blend_high_beam, lamp_blend_high_beam, dt);
        moving |= approach_lamp_level(m_rear_lamp_level, m_rear_lamps ? 1.0f : 0.0f, lamp_rise_position, lamp_fall_position, dt);
        moving |= approach_lamp_level(m_stop_lamp, m_stop_target, lamp_rise_stop, lamp_fall_stop, dt);
        if (moving)
        {
            ApplyLamps();
        }
    }

    void Car::TickTrafficBody(float delta_time, float acceleration, float speed, float curvature, float camera_distance_squared)
    {
        if (!m_externally_controlled || m_is_occupied || !m_body_entity || !m_definition || delta_time <= 0.0f)
            return;

        // Rotate only the fitted shell around the axle line. The chassis
        // root and the four wheel entities keep their road pose.
        auto& body = m_traffic_body;
        constexpr float near_sq = 70.0f * 70.0f;
        constexpr float far_sq = 130.0f * 130.0f;
        if (camera_distance_squared >= far_sq)
        {
            if (body.active)
            {
                m_body_entity->SetRotationLocal(body.rest);
                body = {};
            }
            return;
        }
        if (!body.active)
        {
            body.rest = m_body_entity->GetRotationLocal();
            body.active = true;
        }

        // Approximate the sprung mass as four equal corner springs. Mass
        // cancels between acceleration torque and stiffness. A shorter roll
        // lever accounts for the roll centre and anti-roll bars.
        const auto& spec = m_definition->performance;
        const float omega = math::pi * std::clamp(spec.front_spring_freq + spec.rear_spring_freq, 2.0f, 5.0f);
        const float wheelbase = std::max(spec.wheelbase, 1.5f);
        const float track = std::max(0.5f * (spec.track_front + spec.track_rear), 1.0f);
        const float compliance = 4.0f * (spec.height * 0.33f) / (omega * omega);
        const float pitch = -acceleration * compliance / (wheelbase * wheelbase);
        const float roll = speed * speed * curvature * compliance * 0.65f / (track * track);
        const math::Vector2 target(std::clamp(pitch, -0.016f, 0.016f), std::clamp(roll, -0.024f, 0.024f));

        // Closed-form critically damped response remains stable when distant
        // cars batch several frames into a single update.
        const float decay = expf(-omega * delta_time);
        const math::Vector2 error = body.angle - target;
        const math::Vector2 step = (body.rate + error * omega) * delta_time;
        body.angle = target + (error + step) * decay;
        body.rate = (body.rate - step * omega) * decay;

        const float fade = std::min(1.0f, (far_sq - camera_distance_squared) / (far_sq - near_sq));
        const math::Vector2 angle = body.angle * fade;
        if (math::Vector2::DistanceSquared(angle, body.applied) < 1.0e-8f) return;
        body.applied = angle;
        m_body_entity->SetRotationLocal(math::Quaternion::FromYawPitchRoll(0.0f, angle.x, angle.y) * body.rest);
    }

    void Car::TickBrakeGlow()
    {
        // the rotors glow only while the simulation heats them, in edit mode they are cold metal
        Physics* physics      = m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
        const bool simulated  = physics && Engine::IsFlagSet(EngineMode::Playing) && CarPhysics::Get(*physics).GetVehicleSimulation();
        const float gain      = std::max(cvar_brake_glow.GetValue(), 0.0f);
        for (int i = 0; i < 4; i++)
        {
            Material* material = m_brake_rotors[i].get();
            if (!material)
            {
                continue;
            }

            float r = 0.0f;
            float g = 0.0f;
            const float celsius = simulated ? CarPhysics::Get(*physics).GetWheelBrakeTemp(static_cast<WheelIndex>(i)) : 0.0f;
            const float nits    = get_brake_glow(celsius, r, g) * gain;
            const float applied = m_brake_glow_nits[i];
            if (nits == applied || (nits > 0.0f && applied > 0.0f && fabsf(nits - applied) < applied * brake_glow_update_ratio))
            {
                continue;
            }
            m_brake_glow_nits[i] = nits;

            // a flat emissive color is in units of the texture emission scale, zero switches the emission off
            const float scale = nits / lighting::lighting_emissive_nits_texture;
            material->SetPropertyRuntime(MaterialProperty::EmissiveColorR, r * scale);
            material->SetPropertyRuntime(MaterialProperty::EmissiveColorG, g * scale);
            material->SetPropertyRuntime(MaterialProperty::EmissiveColorB, 0.0f);
            material->SetPropertyRuntime(MaterialProperty::EmissiveIntensity, 1.0f);
        }
    }

    void Car::BindBodyParts()
    {
        m_openings.clear();
        m_steering_wheel_id = 0;
        // a new body brings a new script, entry stays with e until that script claims it
        m_entry_scripted  = false;
        m_enter_requested = false;
        m_exit_requested  = false;
        m_camera_scripted = false;
        if (!m_body_entity || !m_definition)
        {
            return;
        }

        std::vector<Entity*> descendants;
        m_body_entity->GetDescendants(&descendants);

        // importers can split a multi material node into same named children, the outermost one carries the hinge
        auto find_part = [&descendants](const std::string& part) -> Entity*
        {
            const std::string wanted = to_lower_copy(part);
            Entity* best   = nullptr;
            int best_depth = std::numeric_limits<int>::max();
            for (Entity* entity : descendants)
            {
                if (to_lower_copy(entity->GetObjectName()) != wanted)
                {
                    continue;
                }

                int depth = 0;
                for (Entity* parent = entity->GetParent(); parent; parent = parent->GetParent())
                {
                    depth++;
                }

                if (depth < best_depth)
                {
                    best       = entity;
                    best_depth = depth;
                }
            }
            return best;
        };

        for (const car::body_opening& opening : m_definition->body_openings)
        {
            Entity* entity = find_part(opening.part);
            if (!entity)
            {
                SP_LOG_WARNING("car opening '%s' has no part named '%s'", opening.name.c_str(), opening.part.c_str());
                continue;
            }

            OpeningState state;
            state.entity_id     = entity->GetObjectId();
            state.name          = opening.name;
            state.shut_rotation = entity->GetRotationLocal();
            state.axis          = to_vector(opening.axis).Normalized();
            state.angle         = opening.angle * math::deg_to_rad;
            m_openings.push_back(state);
        }

        Entity* steering_root = nullptr;
        if (!m_definition->steering_wheel_part.empty())
        {
            if (Entity* wheel = find_part(m_definition->steering_wheel_part))
            {
                steering_root         = wheel;
                m_steering_wheel_id   = wheel->GetObjectId();
                m_steering_wheel_rest = wheel->GetRotationLocal();
            }
            else
            {
                SP_LOG_WARNING("car steering wheel part '%s' not found", m_definition->steering_wheel_part.c_str());
            }
        }

        // driver anchors are written in body model space with the body at rest, which is how it stands right now, so each
        // one is placed in that space and then handed to the part it rides, a grip on the rim turns with the wheel from here on
        for (const car::driver_anchor& anchor : m_definition->driver_anchors)
        {
            Entity* parent = m_body_entity;
            if (!anchor.part.empty())
            {
                parent = find_part(anchor.part);
                if (!parent)
                {
                    SP_LOG_WARNING("car driver anchor '%s' has no part named '%s'", anchor.name.c_str(), anchor.part.c_str());
                    parent = m_body_entity;
                }
            }

            Entity* entity = World::CreateEntity();
            entity->SetObjectName("driver_" + anchor.name);
            entity->SetTransient(true);
            entity->SetParent(m_body_entity);
            entity->SetPositionLocal(to_vector(anchor.position));
            entity->SetRotationLocal(math::Quaternion::FromLookRotation(to_vector(anchor.forward), to_vector(anchor.up)));
            if (parent != m_body_entity)
            {
                // Scripted steering uses the driver anchor without a native steering actuator.
                if (anchor.name == "wheel")
                    steering_root = parent;

                const math::Vector3 position    = entity->GetPosition();
                const math::Quaternion rotation = entity->GetRotation();
                entity->SetParent(parent);
                entity->SetPosition(position);
                entity->SetRotation(rotation);
            }
        }

        // The rim, spokes and buttons share the column pivot even when the importer
        // splits them into separate meshes with origins far from the wheel.
        if (steering_root)
        {
            const float scale = m_body_entity->GetScale().x;
            const float radius = (m_definition->rim_radius + m_definition->rim_tube) * scale;
            const float half_width = m_definition->rim_tube * scale;
            std::vector<Entity*> parts = { steering_root };
            steering_root->GetDescendants(&parts);
            for (Entity* part : parts)
            {
                if (Render* render = part->GetComponent<Render>())
                    render->SetMotionBlurDisc(steering_root->GetObjectId(), radius, half_width);
            }
        }

        // the body's lua lives and dies with the body, a car swap builds a new body and with it new scripts
        // Script::Load defers the lua to the main thread while a world loads, prefabs build bodies on loader threads
        for (const std::string& file : m_definition->body_scripts)
        {
            Entity* script_entity = World::CreateEntity();
            script_entity->SetObjectName(FileSystem::GetFileNameWithoutExtensionFromFilePath(file));
            script_entity->SetTransient(true);
            script_entity->SetParent(m_body_entity);

            pugi::xml_document document;
            pugi::xml_node node = document.append_child("script");
            node.append_attribute("file_path") = file.c_str();
            script_entity->AddComponent<Script>()->Load(node);
        }
    }

    void Car::TickBodyParts()
    {
        const float dt = std::clamp(static_cast<float>(Timer::GetDeltaTimeSec()), 0.0f, 0.1f);

        // a door takes about a second to swing through its arc, eased at both ends
        constexpr float opening_speed = 1.0f;
        for (OpeningState& opening : m_openings)
        {
            Entity* entity = World::GetEntityById(opening.entity_id);
            if (!entity)
            {
                continue;
            }

            const float step = opening_speed * dt;
            opening.amount   = opening.amount < opening.target ? std::min(opening.amount + step, opening.target) : std::max(opening.amount - step, opening.target);
            const float eased = opening.amount * opening.amount * (3.0f - 2.0f * opening.amount);
            entity->SetRotationLocal(math::Quaternion::FromAxisAngle(opening.axis, opening.angle * eased) * opening.shut_rotation);
        }

        if (m_steering_wheel_id != 0 && m_vehicle_entity)
        {
            Entity* wheel     = World::GetEntityById(m_steering_wheel_id);
            Physics* physics  = m_vehicle_entity->GetComponent<Physics>();
            if (wheel && physics)
            {
                const auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
                const float steering = std::clamp(simulation ? simulation->get_handwheel_fraction() : 0.0f, -1.0f, 1.0f);
                const math::Vector3 axis = to_vector(m_definition->steering_wheel_axis).Normalized();
                wheel->SetRotationLocal(math::Quaternion::FromAxisAngle(axis, steering * m_definition->steering_wheel_lock * math::deg_to_rad) * m_steering_wheel_rest);
            }
        }
    }

    bool Car::SetOpeningTarget(const std::string& name, float target)
    {
        const std::string wanted = to_lower_copy(name);
        bool found = false;
        for (OpeningState& opening : m_openings)
        {
            if (wanted == "all" || to_lower_copy(opening.name) == wanted)
            {
                opening.target = std::clamp(target, 0.0f, 1.0f);
                found = true;
            }
        }
        return found;
    }

    void Car::ToggleOpenings()
    {
        // any opening ajar closes everything, otherwise everything opens
        const bool any_open = std::any_of(m_openings.begin(), m_openings.end(), [](const OpeningState& opening) { return opening.target > 0.0f; });
        SetOpeningTarget("all", any_open ? 0.0f : 1.0f);
    }

    std::vector<Car::OpeningStatus> Car::GetOpenings() const
    {
        std::vector<OpeningStatus> result;
        for (const OpeningState& opening : m_openings)
        {
            result.push_back({ opening.name, opening.amount, opening.target });
        }
        return result;
    }

    void Car::SetSteeringRequest(float value)
    {
        m_steering_request = std::clamp(value, -1.0f, 1.0f);
        SetSteering(m_steering_request);
    }
    Material* Car::GetPaintMaterial() const
    {
        return m_paint_materials.empty() ? nullptr : m_paint_materials.front().get();
    }

    void Car::SetPaintProperty(MaterialProperty property, float value)
    {
        for (const std::shared_ptr<Material>& material : m_paint_materials)
        {
            material->SetPropertyRuntime(property, value);
        }
    }

    void Car::TickShowroomPanel()
    {
        if (!Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        Car* showroom_car = nullptr;
        for (Car* car : GetAll())
        {
            Entity* root = car ? car->GetRootEntity() : nullptr;
            if (car && car->m_paint_picker && !car->m_cinematic && !car->IsViewed() && !car->m_paint_materials.empty() && root && root->IsActive())
            {
                showroom_car = car;
                break;
            }
        }

        if (!showroom_car)
        {
            return;
        }

        if (Input::GetKeyDown(KeyCode::P) && !Input::GetKey(KeyCode::Ctrl_Left))
        {
            s_paint_picker_hidden = !s_paint_picker_hidden;
        }

        car_hud::draw_showroom_panel(showroom_car, s_paint_picker_hidden);
    }

    math::BoundingBox Car::GetCarAABB() const
    {
        if (!m_body_entity)
        {
            return math::BoundingBox::Unit;
        }

        math::BoundingBox combined(math::Vector3::Infinity, math::Vector3::InfinityNeg);
        std::vector<Entity*> descendants;
        m_body_entity->GetDescendants(&descendants);
        descendants.push_back(m_body_entity);

        for (Entity* entity : descendants)
        {
            if (Render* render = entity->GetComponent<Render>())
            {
                combined.Merge(render->GetBoundingBox());
            }
        }

        return combined;
    }

    Entity* Car::CreateBody(std::vector<Entity*>* out_excluded_entities)
    {
        SP_PROFILE_CPU();
        if (!m_definition)
        {
            return nullptr;
        }
        uint32_t mesh_flags  = Mesh::GetDefaultFlags();
        mesh_flags          &= ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);
        // Keep the lamp inserts and their covers on the same authored surface in raster and ray tracing.
        if (m_is_drivable)
            mesh_flags |= static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry);

        std::shared_ptr<Mesh> mesh_car = ResourceCache::Load<Mesh>(m_definition->body_model, mesh_flags);
        if (!mesh_car)
        {
            return nullptr;
        }

        Entity* mesh_root = mesh_car->GetRootEntity();
        if (!mesh_root)
        {
            return nullptr;
        }

        // mesh root is shared via the resource cache, clone so every car instance gets its own hierarchy
        // the cached template tree is transient so it never leaks into the world file or gets stripped on play stop
        Entity* car_entity = mesh_root->Clone();
        // The cached template is transient, but an authored car's generated parts
        // must participate in play-pose capture regardless of which car loaded first.
        set_entity_tree_transient(car_entity, false);
        car_entity->SetActive(true);
        mesh_root->SetActive(false);
        set_entity_tree_transient(mesh_root, true);

        car_entity->SetObjectName(FileSystem::GetFileNameWithoutExtensionFromFilePath(m_definition->file_path));
        car_entity->SetScale(m_definition->body_scale);
        car_entity->AddTag("body");

        // deactivate the baked in parts the definition hides, the spawned wheel entities replace them
        {
            std::vector<Entity*> descendants;
            car_entity->GetDescendants(&descendants);

            for (Entity* descendant : descendants)
            {
                std::string entity_name = to_lower_copy(descendant->GetObjectName());

                bool is_excluded_part = false;
                for (const std::string& part : m_definition->body_hide_parts)
                {
                    if (entity_name.find(to_lower_copy(part)) != std::string::npos)
                    {
                        is_excluded_part = true;
                        break;
                    }
                }

                if (is_excluded_part)
                {
                    descendant->SetActive(false);

                    if (out_excluded_entities)
                    {
                        out_excluded_entities->push_back(descendant);
                    }
                }
            }
        }

        // material presets
        {
            std::vector<Entity*> descendants;
            car_entity->GetDescendants(&descendants);
            CarMaterialClones material_clones;
            m_paint_materials.clear();
            m_paint_color_textures.clear();
            m_carbon_weave = nullptr;
            m_lamp_white.clear();
            m_lamp_red.clear();
            auto add_lamp = [](std::vector<LampMaterial>& lamps, const std::shared_ptr<Material>& material, bool stop_only = false)
            {
                const bool known = std::any_of(lamps.begin(), lamps.end(), [&material](const LampMaterial& lamp) { return lamp.material == material; });
                if (!known)
                {
                    // the source's own emissive would shine through a lamp that is switched off, the albedo emission is the lamp
                    material->SetPropertyRuntime(MaterialProperty::EmissiveIntensity, 0.0f);
                    lamps.push_back({ material, material->GetProperty(MaterialProperty::EmissiveFromAlbedo), stop_only });
                }
            };
            auto clone_material =
                [&](Render* render, const char* slot_name)
                {
                    return clone_car_material(
                        car_entity,
                        render,
                        slot_name,
                        material_clones
                    );
                };
            for (Entity* descendant : descendants)
            {
                Render* render = descendant->GetComponent<Render>();
                if (!render || !render->GetMaterial())
                {
                    continue;
                }

                const std::string context = get_material_context(descendant, render);
                const CarMaterialSlot material_slot = resolve_car_material_slot(descendant, render);
                if (material_slot == CarMaterialSlot::MainGlass && (contains(context, "object_58") || contains(context, "windshield")))
                {
                    m_window_entity = descendant;
                }
                if (!m_customize_materials)
                {
                    continue;
                }

                switch (material_slot)
                {
                    case CarMaterialSlot::BodyPaint:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "body_paint"))
                        {
                            if (std::find(m_paint_materials.begin(), m_paint_materials.end(), material) == m_paint_materials.end())
                            {
                                m_paint_materials.push_back(material);
                                m_paint_color_textures.push_back(material->GetTexture(MaterialTextureType::Color));
                            }
                        }
                        break;
                    }
                    case CarMaterialSlot::CarbonTrim:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "carbon_trim"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::CarbonFiber, false);
                            if (!m_carbon_weave)
                            {
                                m_carbon_weave = material->GetTexture(MaterialTextureType::Color);
                            }
                        }
                        break;
                    }
                    case CarMaterialSlot::TireRubber:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "tire_rubber"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::RubberTire, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::RimMetal:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "rim_metal"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::Chrome, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::HeadlightLens:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "headlight_lens"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::HeadlightLens, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::TaillightLens:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "taillight_lens"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::TaillightLens, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::MainGlass:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "main_glass"))
                        {
                            // smoked engine covers use tinted glass, windshields and side glass stay clear
                            const MaterialSurfacePreset glass_preset = contains(context, "engine")
                                ? MaterialSurfacePreset::GlassTinted
                                : MaterialSurfacePreset::GlassClear;
                            material->ApplySurfacePreset(glass_preset, false);
                        }

                        if (contains(context, "object_58") || contains(context, "windshield"))
                        {
                            m_window_entity = descendant;
                        }
                        break;
                    }
                    case CarMaterialSlot::MirrorGlass:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "mirror_glass"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::Chrome, false);
                            // a metal without roughness is a perfect mirror, its rays also pass the car's own windows
                            material->SetPropertyRuntime(MaterialProperty::Roughness, 0.0f);
                        }
                        break;
                    }
                    case CarMaterialSlot::EngineMetal:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "engine_metal"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::PolishedMetal, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::BrakeDisc:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "brake_disc"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::BrakeDisc, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::InteriorLeather:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "interior_leather"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::Leather, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::BlackTrim:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "black_trim"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::BlackPlastic, false);
                        }
                        break;
                    }
                    case CarMaterialSlot::EmissiveRedLight:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "emissive_red_light"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::EmissiveRedLight, false);
                            add_lamp(m_lamp_red, material, contains(context, "break") || contains(context, "brake") || contains(context, "stop"));
                        }
                        break;
                    }
                    case CarMaterialSlot::EmissiveWhiteLight:
                    {
                        if (std::shared_ptr<Material> material =
                            clone_material(render, "emissive_white_light"))
                        {
                            material->ApplySurfacePreset(MaterialSurfacePreset::EmissiveWhiteLight, false);
                            add_lamp(m_lamp_white, material);
                        }
                        break;
                    }
                    case CarMaterialSlot::Unknown:
                    default:
                    {
                        break;
                    }
                }
            }

            // painted after the walk, the carbon finish needs the trim's weave which can come later in the hierarchy
            ApplyPaintAll();
            ApplyLamps();
        }

        return car_entity;
    }

    Entity* Car::SpawnWheelBase()
    {
        if (!m_definition || m_definition->wheel_model.empty())
        {
            return nullptr;
        }

        uint32_t mesh_flags  = Mesh::GetDefaultFlags();
        mesh_flags          &= ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);
        // Retain authored LOD 0, but let distant traffic use generated LODs.

        std::shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(m_definition->wheel_model, mesh_flags);
        if (!mesh)
        {
            return nullptr;
        }

        Entity* wheel_root = mesh->GetRootEntity();
        if (!wheel_root)
        {
            return nullptr;
        }

        // A single-root glTF can put the tire directly on the imported root.
        Entity* wheel_source = wheel_root->GetComponent<Render>() ? wheel_root : wheel_root->GetChildByIndex(0);
        if (!wheel_source)
        {
            return nullptr;
        }

        // clone the cached wheel root because each car owns wheel transforms
        Entity* wheel_base = wheel_source->Clone();
        set_entity_tree_transient(wheel_base, false);
        wheel_base->SetParent(nullptr);
        wheel_base->SetActive(true);
        wheel_root->SetActive(false);
        set_entity_tree_transient(wheel_root, true);

        // Tires and rims stay clean even when their contact patch enters the terrain blend band.
        std::vector<Entity*> wheel_parts = {wheel_base};
        wheel_base->GetDescendants(&wheel_parts);
        for (Entity* part : wheel_parts)
        {
            if (Render* render = part->GetComponent<Render>())
            {
                render->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
                bool rotates = true;
                for (Entity* ancestor = part; ancestor && ancestor != wheel_base; ancestor = ancestor->GetParent())
                {
                    if (ancestor->GetObjectName() == "brake_caliper")
                    {
                        rotates = false;
                        break;
                    }
                }
                if (Material* material = render->GetMaterial())
                    material->SetPropertyRuntime(MaterialProperty::MotionBlurRadial, rotates ? 1.0f : 0.0f);
            }
        }

        // wheel bounds must be measured at unit scale before absolute dimension scaling
        wheel_base->SetScale(1.0f);

        if (Render* render = wheel_base->GetComponent<Render>())
        {
            Material* material = render->GetMaterial();
            if (!m_definition->wheel_albedo.empty())
            {
                material->SetTexture(MaterialTextureType::Color, m_definition->wheel_albedo);
            }
            if (!m_definition->wheel_metalness.empty())
            {
                material->SetTexture(MaterialTextureType::Metalness, m_definition->wheel_metalness);
            }
            if (!m_definition->wheel_normal.empty())
            {
                material->SetTexture(MaterialTextureType::Normal, m_definition->wheel_normal);
            }
            if (!m_definition->wheel_roughness.empty())
            {
                material->SetTexture(MaterialTextureType::Roughness, m_definition->wheel_roughness);
            }
            material->SetPropertyRuntime(MaterialProperty::MotionBlurRadial, 1.0f);
        }

        return wheel_base;
    }

    void Car::CreateDrivableModel(Physics* physics, bool replacing)
    {
        m_traffic_body = {};
        auto& vehicle = CarPhysics::Get(*physics);
        vehicle.ClearSuspensionVisuals();
        std::vector<Entity*> excluded;
        m_body_entity = CreateBody(&excluded);
        if (m_body_entity)
        {
            m_body_entity->SetParent(m_vehicle_entity);
            if (replacing) mark_entity_tree_transient(m_body_entity);
            fit_body(m_body_entity, *m_definition, physics, excluded);
            BindBodyParts();

            for (const auto& binding : m_definition->suspension_visuals)
            {
                if (Entity* part = m_body_entity->GetDescendantByName(binding.part))
                {
                    excluded.push_back(part);
                    vehicle.AddSuspensionVisual(part, static_cast<int>(binding.role), binding.corner, binding.index);
                }
                else
                {
                    SP_LOG_WARNING("suspension visual part '%s' not found on '%s'", binding.part.c_str(), m_definition->name.c_str());
                }
            }

            vehicle.SetChassisEntity(m_body_entity, excluded);
        }

        CreateWheels(physics);
    }

    void Car::CreateWheels(Physics* physics)
    {
        SP_PROFILE_CPU();
        Entity* wheel_base = SpawnWheelBase();
        if (!wheel_base)
        {
            return;
        }

        auto& vehicle = CarPhysics::Get(*physics);
        const char* names[] = { "wheel_front_left", "wheel_front_right", "wheel_rear_left", "wheel_rear_right" };

        // Only the imported parts belong to the model. Prefabs attach effects and
        // scripts to the four wheel entities and can keep those references for life.
        for (Entity* part : wheel_base->GetChildren()) part->AddTag("wheel_visual");
        for (int i = 0; i < car::wheel_count; ++i)
        {
            const auto index = static_cast<WheelIndex>(i);
            Entity* model = i == car::wheel_count - 1 ? wheel_base : wheel_base->Clone();
            Entity* wheel = vehicle.GetWheelEntity(index);
            if (wheel)
            {
                // Drop the previous tire deformation, caliper and rest pose before rebinding.
                vehicle.SetWheelEntity(index, nullptr);
                for (Entity* part : wheel->GetChildren())
                {
                    if (!part->HasTag("wheel_visual")) continue;
                    mark_entity_tree_transient(part);
                    part->SetActive(false);
                    World::RemoveEntity(part);
                }

                if (Render* source = model->GetComponent<Render>())
                {
                    Render* render = wheel->AddComponent<Render>();
                    render->ClearBoundingBoxOverride();
                    render->SetAllowBlasUpdate(false);
                    render->CopyFrom(*source);
                }
                else if (Render* render = wheel->GetComponent<Render>())
                {
                    render->ClearMesh();
                }
                for (Entity* part : model->GetChildren())
                {
                    mark_entity_tree_transient(part);
                    part->SetParent(wheel);
                }
                model->SetTransient(true);
                model->SetActive(false);
                World::RemoveEntity(model);
            }
            else
            {
                wheel = model;
                wheel->SetObjectName(names[i]);
                wheel->SetParent(m_vehicle_entity);
                wheel->SetPrefabTransformOverrideEnabled(false);
                tag_wheel(wheel, i < 2, i % 2 == 0);
            }

            place_wheel(vehicle, wheel, i);
            vehicle.SetWheelEntity(index, wheel);

            // Each rotor glows independently, even when the wheel mesh is shared.
            m_brake_rotors[i]    = nullptr;
            m_brake_glow_nits[i] = 0.0f;

            std::vector<Entity*> parts = { wheel };
            wheel->GetDescendants(&parts);
            for (Entity* part : parts)
            {
                Render* render = part->GetComponent<Render>();
                if (!render || !render->GetMaterial() || to_lower_copy(part->GetObjectName()).find("rotor") == std::string::npos)
                {
                    continue;
                }

                const std::string resource_name = "car_" + std::to_string(m_vehicle_entity->GetObjectId()) + "_brake_rotor_" + std::to_string(i) + std::string(EXTENSION_MATERIAL);
                std::shared_ptr<Material> material = render->GetMaterial()->Clone(resource_name);
                material->SetPersistent(false);
                render->SetMaterial(material);
                m_brake_rotors[i] = material;
                break;
            }
        }
    }

    void Car::CreatePropWheels(Entity* root, const std::vector<Entity*>& baked_wheel_entities)
    {
        if (!m_definition)
        {
            return;
        }

        // where the nose of the body model points along its local z axis
        const float forward_z = m_definition->body_forward_z < 0.0f ? -1.0f : 1.0f;

        auto spots = measure_tires(root, baked_wheel_entities);

        // wheels only car or unexpected model, fall back to the performance geometry
        if (m_definition->body_is_placeholder || spots.size() != 4)
        {
            if (!m_definition->body_is_placeholder && !spots.empty())
            {
                SP_LOG_WARNING("expected 4 tire groups but measured %zu, using preset geometry for the wheels", spots.size());
            }
            spots.clear();
            const ::car::car_preset& performance = m_definition->performance;
            const float wheelbase   = performance.wheelbase   > 0.0f ? performance.wheelbase   : 2.6f;
            const float track_front = performance.track_front > 0.0f ? performance.track_front : 1.6f;
            const float track_rear  = performance.track_rear  > 0.0f ? performance.track_rear  : 1.6f;
            const float front_z     = wheelbase * 0.5f * forward_z;
            const float rear_z      = -front_z;
            spots.push_back({ math::Vector3(-track_front * 0.5f, 0.0f, front_z), 0.34f });
            spots.push_back({ math::Vector3( track_front * 0.5f, 0.0f, front_z), 0.34f });
            spots.push_back({ math::Vector3(-track_rear  * 0.5f, 0.0f, rear_z),  0.34f });
            spots.push_back({ math::Vector3( track_rear  * 0.5f, 0.0f, rear_z),  0.34f });
        }

        // the pair on the nose side of the axle midpoint is the front axle
        float mid_z = 0.0f;
        for (const WheelSpot& spot : spots)
        {
            mid_z += spot.position_local.z;
        }
        mid_z /= static_cast<float>(spots.size());
        for (WheelSpot& spot : spots)
        {
            spot.is_front = (spot.position_local.z - mid_z) * forward_z > 0.0f;
        }

        Entity* wheel_base = SpawnWheelBase();
        if (!wheel_base)
        {
            return;
        }

        for (size_t i = 0; i < spots.size(); i++)
        {
            const WheelSpot& spot = spots[i];
            Entity* wheel         = (i == spots.size() - 1) ? wheel_base : wheel_base->Clone();

            scale_wheel_to_radius(wheel, spot.radius);
            wheel->SetParent(root);
            wheel->SetPositionLocal(spot.position_local);

            // rims face outward, the outboard side follows the x sign
            const bool is_left = (spot.position_local.x * forward_z) < 0.0f;
            if (spot.position_local.x > 0.0f)
            {
                wheel->SetRotationLocal(math::Quaternion::FromAxisAngle(math::Vector3::Up, math::pi));
            }

            std::string name = "wheel_";
            name += spot.is_front ? "front_" : "rear_";
            name += is_left ? "left" : "right";
            wheel->SetObjectName(name);
            tag_wheel(wheel, spot.is_front, is_left);
        }
    }

    void Car::CreateAudioSources(Entity* parent_entity)
    {
        SP_PROFILE_CPU();

        // engine sound (synthesized)
        {
            Entity* sound = World::CreateEntity();
            sound->SetObjectName("sound_engine");
            sound->SetParent(parent_entity);

            AudioSource* audio_source = sound->AddComponent<AudioSource>();
            audio_source->SetLoop(true);
            audio_source->SetPlayOnStart(false);
            audio_source->SetVolume(0.8f);
            audio_source->SetGroup(AudioGroup::Vehicle);
        }

        // the source above holds the shared device open, so its native rate is known now
        std::call_once(audio_synthesizers_once, []()
        {
            const int sample_rate = AudioSource::GetDeviceSampleRate();
            engine_sound::initialize(sample_rate);
            tire_squeal_sound::initialize(sample_rate);
        });

        // door open/close
        {
            Entity* sound = World::CreateEntity();
            sound->SetObjectName("sound_door");
            sound->SetParent(parent_entity);

            AudioSource* audio_source = sound->AddComponent<AudioSource>();
            audio_source->SetAudioClip(World::ResolveResourcePath("cars/shared/sounds/car_door.wav", "models/cars/shared/sounds/car_door.wav"));
            audio_source->SetLoop(false);
            audio_source->SetPlayOnStart(false);
            audio_source->SetGroup(AudioGroup::Vehicle);
        }

        // tire squeal (synthesized)
        {
            Entity* sound = World::CreateEntity();
            sound->SetObjectName("sound_tire_squeal");
            sound->SetParent(parent_entity);

            AudioSource* audio_source = sound->AddComponent<AudioSource>();
            audio_source->SetLoop(true);
            audio_source->SetPlayOnStart(false);
            audio_source->SetVolume(0.0f);
            audio_source->SetGroup(AudioGroup::Vehicle);
        }
    }

    void Car::Tick()
    {
        SP_PROFILE_CPU();
        if (!m_body_entity)
        {
            return;
        }

        const bool is_playing = Engine::IsFlagSet(EngineMode::Playing);
        const bool play_started = is_playing && !m_was_playing;
        // Stop restores the pre-play transforms on the persistent wheel entities.
        // A replacement body stays in the editor and needs its own rest pose.
        if (!is_playing && m_was_playing && m_is_drivable && m_body_entity->IsTransient())
        {
            auto& vehicle = CarPhysics::Get(*m_vehicle_entity->GetComponent<Physics>());
            for (int i = 0; i < car::wheel_count; ++i)
            {
                if (Entity* wheel = vehicle.GetWheelEntity(static_cast<WheelIndex>(i)))
                    place_wheel(vehicle, wheel, i);
            }
        }
        m_was_playing = is_playing;

        // Keep collision under the driver even when another camera owns the view.
        if (m_is_occupied && is_playing)
            PhysicsWorld::SetCollisionInterest(this, GetRootEntity()->GetPosition(), Physics::activation_distance);
        const Physics* lamp_body = m_vehicle_entity && m_is_drivable && is_playing ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
        const float lamp_brake = lamp_body ? CarPhysics::Get(*lamp_body).GetVehicleBrake() : 0.0f;
        TickLamps(static_cast<float>(Timer::GetDeltaTimeSec()), lamp_brake,
            lamp_body && lamp_brake > stop_lamp_pedal_threshold && CarPhysics::Get(*lamp_body).IsAbsActiveAny());
        TickBrakeGlow();

        if (m_dyno)
        {
            Physics* physics = m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
            if (physics && CarPhysics::Get(*physics).GetVehicleSimulation())
            {
                auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
                simulation->mount_dyno(Engine::IsFlagSet(EngineMode::Playing));
                car_hud::draw_dyno_window(this, physics);
                TickVisualization();
                if (Engine::IsFlagSet(EngineMode::Playing)) TickSounds();
            }
            return;
        }

        // lazy camera finding - needed because parallel entity loading means camera might not exist during prefab creation
        // prefer the player flycam (camera under a controller body) over cinematic sequence cameras
        if (m_is_drivable && !default_camera)
        {
            std::vector<Entity*> root_entities;
            World::GetRootEntities(root_entities);

            Entity* fallback = nullptr;
            for (Entity* root_entity : root_entities)
            {
                std::vector<Entity*> descendants;
                root_entity->GetDescendants(&descendants);
                descendants.push_back(root_entity);

                for (Entity* entity : descendants)
                {
                    if (!entity->GetComponent<Camera>())
                    {
                        continue;
                    }

                    Entity* parent = entity->GetParent() ? entity->GetParent() : entity;
                    if (Physics* physics = parent->GetComponent<Physics>())
                    {
                        if (physics->GetBodyType() == BodyType::Controller)
                        {
                            default_camera = parent;
                            break;
                        }
                    }

                    if (!fallback)
                    {
                        fallback = parent;
                    }
                }

                if (default_camera)
                {
                    break;
                }
            }

            if (!default_camera)
            {
                default_camera = fallback;
            }
        }

        // auto-enter car when play mode starts if camera_follows is enabled
        {
            if (!is_playing && m_ai_driver)
            {
                SetAiDriver(nullptr);
            }
            if (!is_playing && m_is_occupied)
            {
                Exit(false);
            }
            if (!is_playing)
            {
                StopSpectating();
            }

            Entity* owner =
                m_vehicle_entity ? m_vehicle_entity->GetParent() : nullptr;
            if (
                play_started &&
                owner &&
                owner->GetComponent<CarReset>()
            )
            {
                ResetToSpawn();
            }

            // only take the wheel if the player is standing next to the car, otherwise they stay on foot
            if (
                m_camera_follows &&
                !m_is_occupied &&
                play_started &&
                IsPlayerInRange()
            )
            {
                Enter();
            }
        }

        if (m_vehicle_entity && m_is_drivable && !Engine::IsFlagSet(EngineMode::Paused))
        {
            if (!m_surface_effects) m_surface_effects = std::make_shared<CarSurfaceEffects>();
            m_surface_effects->Tick(m_vehicle_entity, static_cast<float>(Timer::GetDeltaTimeSec()),
                Engine::IsFlagSet(EngineMode::Playing));
        }
        if (m_ai_driver && Engine::IsPlayingUnpaused())
        {
            m_ai_driver->Tick(std::clamp(static_cast<float>(Timer::GetDeltaTimeSec()), 0.0f, 0.1f));
        }
        TickInput();
        TickSounds();
        TickCameraVibration();
        TickChaseCamera();
        TickMountedCamera();
        TickEnterExit();
        TickViewSwitch();
        TickSummon();
        TickVisualization();
        TickBodyParts();

        if (world_map::IsOpen()) return; // keep map clicks out of the telemetry and car picker windows
        if (IsViewed() && !m_cinematic && world_systems::GetConfig().driver_hud)
        {
            Physics* hud_physics = m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
            car_hud::draw_driver_hud(hud_physics, !m_show_telemetry);
        }
        TickCarPicker();
    }

    void Car::TickInput()
    {
        if (!m_vehicle_entity || !IsViewed())
        {
            return;
        }
        // a spectator gets the camera and the hud, never the pedals, gears or reset
        const bool driving = m_is_occupied && !m_externally_controlled;
        if (!driving || m_camera_scripted || !Engine::IsPlayingUnpaused())
            Input::DisableSteeringWheelFeedback();

        Physics* physics = m_vehicle_entity->GetComponent<Physics>();
        if (!physics || !Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        // toggle telemetry hud even while scripted entry/exit or a non-typing ui widget is active
        if (Input::GetKeyDownUnblocked(KeyCode::F3) || Input::GetKeyDown(KeyCode::Touchpad))
        {
            m_show_telemetry = !m_show_telemetry;
        }

        // climbing in or out the car sits on its handbrake
        if (m_camera_scripted)
        {
            if (driving)
            {
                CarPhysics::Get(*physics).SetVehicleThrottle(0.0f);
                CarPhysics::Get(*physics).SetVehicleBrake(0.0f);
                CarPhysics::Get(*physics).SetVehicleSteering(0.0f);
                CarPhysics::Get(*physics).SetVehicleHandbrake(1.0f);
            }
            return;
        }

        bool is_gamepad_connected = Input::IsGamepadConnected();
        float dt = static_cast<float>(Timer::GetDeltaTimeSec());

        // an external controller owns the pedals when flagged, so keyboard zeros do not overwrite it
        float throttle  = CarPhysics::Get(*physics).GetVehicleThrottle();
        float brake     = CarPhysics::Get(*physics).GetVehicleBrake();
        float steering  = CarPhysics::Get(*physics).GetVehicleSteering();
        float handbrake = CarPhysics::Get(*physics).GetVehicleHandbrake();
        if (driving)
        {
            throttle = 0.0f;
            if (is_gamepad_connected)
            {
                throttle = Input::GetGamepadTriggerRight();
            }
            if (Input::GetKey(KeyCode::Arrow_Up))
            {
                throttle = 1.0f;
            }

            brake = 0.0f;
            if (is_gamepad_connected)
            {
                brake = Input::GetGamepadTriggerLeft();
            }
            if (Input::GetKey(KeyCode::Arrow_Down))
            {
                brake = 1.0f;
            }

            const bool wheel = Input::IsSteeringWheelConnected();
            const float wheel_axis = wheel ? Input::GetSteeringWheelSteering() : 0.0f;
            if (!is_gamepad_connected || !wheel) m_pad_steering = false;
            steering = 0.0f;
            if (is_gamepad_connected)
            {
                // Only use the wider UI dead zone to take control from a
                // wheel. Passing through centre while countersteering must
                // not briefly send an unattended wheel's angle to the rack.
                if (wheel && Input::GetGamepadThumbStickLeft().x != 0.0f)
                    m_pad_steering = true;
                if (!wheel || m_pad_steering)
                {
                    constexpr float deadzone = 0.08f;
                    const float x = Input::GetGamepadThumbStickLeftRaw().x;
                    steering = std::copysign(std::max(0.0f, std::abs(x) - deadzone) / (1.0f - deadzone), x);
                    if (steering != 0.0f)
                        m_wheel_at_pad_input = wheel_axis;
                    else if (std::abs(wheel_axis - m_wheel_at_pad_input) > 0.01f)
                        m_pad_steering = false;
                }
            }
            const bool direct_rack = wheel && !m_pad_steering && !Input::GetKey(KeyCode::Arrow_Left) && !Input::GetKey(KeyCode::Arrow_Right);
            if (wheel)
            {
                throttle = std::max(throttle, Input::GetSteeringWheelAccelerator());
                brake = std::max(brake, Input::GetSteeringWheelBrake());
                if (direct_rack) steering = wheel_axis;
            }
            if (Input::GetKey(KeyCode::Arrow_Left))
            {
                steering = -1.0f;
            }
            if (Input::GetKey(KeyCode::Arrow_Right))
            {
                steering = 1.0f;
            }

            handbrake = (Input::GetKey(KeyCode::Space) || Input::GetKey(KeyCode::Button_East)) ? 1.0f : 0.0f;

            CarPhysics::Get(*physics).SetVehicleThrottle(throttle);
            CarPhysics::Get(*physics).SetVehicleBrake(brake);
            CarPhysics::Get(*physics).SetVehicleSteering(steering, direct_rack);
            auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
            if (direct_rack && simulation && Engine::IsPlayingUnpaused())
            {
                // G29 at 900 degrees lock-to-lock. Fade out parking forces.
                const float motion = std::clamp(physics->GetLinearVelocity().Length() / 6.0f, 0.0f, 1.0f);
                Input::SetSteeringWheelFeedback(simulation->get_handwheel_torque(::car::Simulation::handwheel_lock_rad) * motion);
            }
            else
            {
                Input::DisableSteeringWheelFeedback();
            }
            CarPhysics::Get(*physics).SetVehicleHandbrake(handbrake);
        }

        // camera orbit (mouse right_click drag and or gamepad right thumb stick), the interior view turns the driver's head instead
        const bool interior = m_current_view == CarView::Interior;
        if (m_current_view == CarView::Chase || interior)
        {
            // mouse right_click drag
            {
                bool rmb_down      = Input::GetKeyDown(KeyCode::Click_Right);
                bool rmb_held      = Input::GetKey(KeyCode::Click_Right);
                bool mouse_in_view = Input::GetMouseIsInViewport();

                if (rmb_down && mouse_in_view && !m_orbit_mouse_active)
                {
                    m_orbit_mouse_active        = true;
                    m_orbit_mouse_last_position = Input::GetMousePosition();
                    if (!Window::IsFullScreen())
                    {
                        Input::SetMouseCursorVisible(false);
                    }
                }
                else if (m_orbit_mouse_active && !rmb_held)
                {
                    Input::SetMousePosition(m_orbit_mouse_last_position);
                    if (!Window::IsFullScreen())
                    {
                        Input::SetMouseCursorVisible(true);
                    }
                    m_orbit_mouse_active = false;
                }

                if (m_orbit_mouse_active)
                {
                    math::Vector2 mouse_delta = Input::GetMouseDelta();
                    if (interior)
                    {
                        m_interior_look_yaw   += mouse_delta.x * mouse_orbit_sensitivity_yaw;
                        m_interior_look_pitch += mouse_delta.y * mouse_orbit_sensitivity_yaw;
                    }
                    else
                    {
                        AddCameraOrbitYaw(mouse_delta.x * mouse_orbit_sensitivity_yaw);
                        AddCameraOrbitPitch(mouse_delta.y * mouse_orbit_sensitivity_pitch);
                    }
                }
            }

            // gamepad right thumb stick
            if (is_gamepad_connected)
            {
                math::Vector2 right_stick = Input::GetGamepadThumbStickRight();

                if (fabsf(right_stick.x) > 0.3f)
                {
                    if (interior)
                    {
                        m_interior_look_yaw += right_stick.x * orbit_bias_speed * dt;
                    }
                    else
                    {
                        AddCameraOrbitYaw(right_stick.x * orbit_bias_speed * dt);
                    }
                }

                if (fabsf(right_stick.y) > 0.3f)
                {
                    if (interior)
                    {
                        m_interior_look_pitch += right_stick.y * orbit_bias_speed * dt;
                    }
                    else
                    {
                        AddCameraOrbitPitch(right_stick.y * orbit_bias_speed * dt);
                    }
                }
            }

            m_interior_look_yaw   = std::clamp(m_interior_look_yaw, -interior_look_yaw_max, interior_look_yaw_max);
            // looking back over the shoulder he cannot look as far down, his own collar would be in view
            const float back      = std::clamp((fabsf(m_interior_look_yaw) - interior_neck_yaw_max) / (interior_look_yaw_max - interior_neck_yaw_max), 0.0f, 1.0f);
            const float down_max  = std::lerp(interior_look_pitch_down_max, interior_look_pitch_back_max, back * back * (3.0f - 2.0f * back));
            m_interior_look_pitch = std::clamp(m_interior_look_pitch, -interior_look_pitch_up_max, down_max);

            // manual recenter, keyboard c or right stick click
            if (Input::GetKeyDown(KeyCode::C) || Input::GetKeyDown(KeyCode::Right_Stick))
            {
                m_chase_camera.yaw_bias   = 0.0f;
                m_chase_camera.pitch_bias = 0.0f;
                m_interior_look_yaw       = 0.0f;
                m_interior_look_pitch     = 0.0f;
            }
        }

        if (Input::GetKeyDown(KeyCode::R) || Input::GetKeyDown(KeyCode::Button_South))
            Recover();

        // cycle the headlights off, low beam, high beam, a spectator can switch them too
        if (Input::GetKeyDown(KeyCode::L) || Input::GetKeyDown(KeyCode::DPad_Up))
        {
            CycleHeadlights();
        }

        if (Input::GetKeyDown(KeyCode::Back))
        {
            m_controller_feedback_enabled = !m_controller_feedback_enabled;
        }
        if (driving && !road_race::ConsumesCarInput() && Input::GetKeyDown(KeyCode::DPad_Left))
        {
            if (auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation())
                simulation->set_manual_transmission(!simulation->get_manual_transmission());
        }

        // manual gear shifting (gran turismo style: L1/pgdn down, R1/pgup up)
        if (driving && (Input::GetKeyDown(KeyCode::Left_Shoulder) || Input::GetKeyDown(KeyCode::Paddle2) || Input::GetKeyDown(KeyCode::Page_Down)))
        {
            CarPhysics::Get(*physics).ShiftDown();
        }
        if (driving && (Input::GetKeyDown(KeyCode::Right_Shoulder) || Input::GetKeyDown(KeyCode::Paddle1) || Input::GetKeyDown(KeyCode::Page_Up)))
        {
            CarPhysics::Get(*physics).ShiftUp();
        }

        if (auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation())
        {
            if (driving) simulation->set_nitrous(!Input::IsBlockedByUi() && Input::GetKey(KeyCode::N));
            else if (!m_externally_controlled) simulation->set_nitrous(false);
        }
        TickControllerFeedback(physics, dt);
    }

    void Car::TickControllerFeedback(Physics* physics, float dt)
    {
        auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
        if (!simulation || !Input::IsGamepadConnected() || Input::IsBlockedByUi() ||
            m_externally_controlled || !m_is_occupied || !m_controller_feedback_enabled)
        {
            Input::GamepadStopFeedback();
            m_haptic_initialized = false;
            m_haptic_left = m_haptic_right = m_haptic_shift = 0.0f;
            return;
        }

        // Discontinuities (reset, pause, long frame) must not feel like a landing.
        if (dt <= 0.0f || dt > 0.1f)
        {
            Input::GamepadStopFeedback();
            m_haptic_initialized = false;
            m_haptic_left = m_haptic_right = m_haptic_shift = 0.0f;
            return;
        }
        const float speed = physics->GetLinearVelocity().Length();
        const float motion = std::clamp(speed / 6.0f, 0.0f, 1.0f);
        float slip = 0.0f;
        float front_scrub = 0.0f;
        float front_moment = 0.0f;
        float rear_scrub = 0.0f;
        float road = 0.0f;
        float bump = 0.0f;
        bool grounded = false;
        for (int i = 0; i < 4; ++i)
        {
            const float compression = simulation->get_wheel_compression(i);
            const bool contact = simulation->is_wheel_grounded(i);
            if (contact)
            {
                grounded = true;
                const float load = std::clamp(CarPhysics::Get(*physics).GetWheelTireLoad(static_cast<WheelIndex>(i)) / 1500.0f, 0.0f, 1.0f);
                const float tread_speed = fabsf(simulation->get_wheel_angular_velocity(i)) * simulation->get_wheel_effective_radius(i);
                const float tire_motion = std::clamp((std::max(speed, tread_speed) - 0.5f) / 3.0f, 0.0f, 1.0f);
                // Normalize dissipated contact power by the loaded tire's
                // force and speed. This catches combined slip on loose
                // surfaces before either individual slip threshold is crossed.
                const auto& state = simulation->get_wheel_state(i);
                // Reference torque for a loaded front axle with full pneumatic trail.
                if (i < 2) front_moment += state.peak_force_lat * state.contact_patch_length / 6.0f;
                const float speed_scale = std::max(std::max(speed, tread_speed), 1.0f);
                const float work = state.slip_power / std::max(state.tire_load * speed_scale, 1.0f);
                const float scrub = std::clamp(work * 4.0f, 0.0f, 1.0f) * state.friction_use * load * tire_motion;
                const float lateral = fabsf(state.lateral_force) / std::max(fabsf(state.lateral_force) + fabsf(state.longitudinal_force), 1.0f);
                slip = std::max(slip, scrub * (1.0f - lateral));
                // Front washout buzzes in the high motor, rear breakaway
                // builds a distinct low-frequency cue.
                float& axle_scrub = i < 2 ? front_scrub : rear_scrub;
                axle_scrub = std::max(axle_scrub, scrub * lateral);
                if (m_haptic_initialized)
                    bump = std::max(bump, std::clamp(fabsf(compression - m_haptic_compression[i]) / dt * 0.25f, 0.0f, 0.65f) * load);
                const auto surface = simulation->get_wheel_surface(i);
                float roughness = 0.015f;
                if (surface == car::surface_gravel) roughness = 0.18f;
                if (surface == car::surface_dirt) roughness = 0.12f;
                if (surface == car::surface_grass) roughness = 0.09f;
                road += roughness * motion * load * 0.25f;
            }
            m_haptic_compression[i] = compression;
        }

        const int gear = simulation->get_current_gear();
        if (m_haptic_initialized && gear != m_haptic_gear)
            m_haptic_shift = 0.4f;
        m_haptic_gear = gear;
        m_haptic_initialized = true;
        m_haptic_shift *= expf(-dt / 0.065f);
        m_haptic_phase = fmodf(m_haptic_phase + dt, 10.0f);

        const float throttle = CarPhysics::Get(*physics).GetVehicleThrottle();
        const float brake = CarPhysics::Get(*physics).GetVehicleBrake();
        const float rpm = std::clamp((CarPhysics::Get(*physics).GetEngineRPM() - CarPhysics::Get(*physics).GetIdleRPM()) /
            std::max(CarPhysics::Get(*physics).GetRedlineRPM() - CarPhysics::Get(*physics).GetIdleRPM(), 1.0f), 0.0f, 1.0f);
        const float load = std::clamp(fabsf(simulation->get_engine_output_torque()) /
            std::max(simulation->get_spec().engine_peak_torque, 1.0f), 0.0f, 1.0f);
        const bool abs = grounded && brake > 0.01f && simulation->is_abs_active_any();
        const bool tc = grounded && throttle > 0.01f && simulation->is_tc_active();
        const bool limiter = simulation->get_rev_limiter_active();
        const float pulse = 0.5f + 0.5f * sinf(m_haptic_phase * 25.0f * math::pi * 2.0f);
        const float engine = simulation->get_engine_running() ? (0.015f + load * 0.055f) * (0.6f + rpm * 0.4f) : 0.0f;
        const float texture = road * (0.55f + 0.45f * sinf(m_haptic_phase * 43.0f * math::pi * 2.0f));
        // Give the driver a load cue that relaxes as the front washes out.
        // The separate high motor still signals sliding contact.
        // Virtual work: rack force times dx/d(road angle) is the equivalent
        // steering moment. Use the local linkage ratio even near full lock.
        const auto& linkage = simulation->get_multibody_state();
        const float position = std::clamp(fabsf(simulation->get_rack_fraction()), 0.0f, 1.0f);
        const float span = 0.5f / linkage.rack_intervals;
        const float lo = std::max(0.0f, position - span);
        const float hi = std::min(1.0f, position + span);
        const float angle = simulation->road_angle_from_rack(hi) - simulation->road_angle_from_rack(lo);
        const float arm = angle > 1e-5f ? linkage.rack_travel * (hi - lo) / angle : 0.0f;
        const float effort = front_moment > 1.0f ? std::clamp(fabsf(simulation->get_filtered_rack_reaction()) * arm / front_moment, 0.0f, 1.0f) : 0.0f;
        const float low = std::clamp(engine + bump + texture + effort * motion * 0.14f + rear_scrub * 0.42f + m_haptic_shift, 0.0f, 0.85f);
        const float high = std::clamp(slip * 0.3f + front_scrub * 0.38f + texture + bump * 0.35f +
            (abs ? pulse * 0.35f : 0.0f) + (tc ? pulse * 0.2f : 0.0f) + (limiter ? pulse * 0.15f : 0.0f), 0.0f, 0.85f);
        // Fast attack and a short release preserve impacts without frame-to-frame buzzing.
        m_haptic_left = std::max(low, m_haptic_left * expf(-dt / 0.045f));
        m_haptic_right = std::max(high, m_haptic_right * expf(-dt / 0.045f));
        Input::GamepadDrivingFeedback(m_haptic_left, m_haptic_right,
            grounded ? 0.25f + brake * 0.4f : 0.1f,
            0.12f + load * 0.25f, abs, tc, rpm, limiter);
    }

    namespace drive_audio
    {
        // There is one viewed car and one shared engine synthesizer. Only the
        // SDL callback owns the ringing tail. A negative command cancels it.
        static std::atomic<float> pending_impact{0};

        struct ImpactVoice
        {
            float dt = 1.0f / std::max(AudioSource::GetDeviceSampleRate(), 1);
            float age = 0, level = 0;
            tire_squeal_sound::noise_gen noise;

            void Mix(float* buffer, int count)
            {
                const float command = pending_impact.exchange(0, std::memory_order_relaxed);
                if (command < 0)
                    level = 0;
                else if (command > 0 && (level == 0 || age > 0.07f || command > level * 1.5f))
                {
                    level = command;
                    age = 0;
                }
                for (int i = 0; i < count && level > 0; ++i, age += dt)
                {
                    // Short crunch followed by the low resonance of the body.
                    const float phase = 2.0f * math::pi * age;
                    const float ring = sinf(phase * 73.0f) + 0.35f * sinf(phase * 183.0f);
                    const float sample = level * (0.28f * ring * expf(-24.0f * age) + 0.22f * noise.white() * expf(-65.0f * age));
                    buffer[2 * i]     += sample;
                    buffer[2 * i + 1] += sample;
                    if (age >= 0.32f) level = 0;
                }
            }
        };

        static void SetEngine(const Frame& f, engine_sound::listener_view view, Entity* vehicle)
        {
            // Bank zero is on the car's left. Pan it relative to the current camera.
            float pan = 1.0f;
            if (Camera* camera = World::GetCamera())
                pan = std::clamp(math::Vector3::Dot(vehicle->GetRight(), camera->GetEntity()->GetRight()), -1.0f, 1.0f);
            engine_sound::set_parameters(f.rpm, f.throttle, f.load, f.boost, f.limiter != 0, static_cast<int>(f.gear),
                f.shifting != 0, view, f.gearbox_rpm, f.overrun != 0, pan, f.torque);
            engine_sound::set_electric(f.motor_rpm, f.motor_load);
        }

        Frame Capture(Car* car)
        {
            if (!car || !car->GetRootEntity()) return {};
            Entity* vehicle = car->GetRootEntity();
            Frame frame = car->m_sound_frame;
            // Contacts and visual poses belong to the same completed simulation batch.
            // Use closing speed because the first CCD touch can report no impulse.
            for (const auto& contact : PhysicsWorld::GetFrameContacts())
            {
                const bool is_a = (contact.tracked_actor_mask & 1u) && contact.entity_a == vehicle;
                const bool is_b = (contact.tracked_actor_mask & 2u) && contact.entity_b == vehicle;
                if (!is_a && !is_b) continue;
                const float speed = -contact.relative_velocity.Dot(contact.normal);
                if (speed > 1.2f) frame.impact = std::max(frame.impact, speed);
            }
            return frame;
        }

        void Apply(Car* car, const Frame& frame, bool playing, bool seek)
        {
            if (!car || !car->IsViewed() || !car->GetRootEntity()) return;
            if (car->m_sound_preview == Car::SoundPreview::Off)
                car->TickSounds(); // ensure both streams are bound, even just after entering a car
            else if (!playing && car->m_sound_preview == Car::SoundPreview::Paused)
                return;

            const bool resume = car->m_sound_preview != Car::SoundPreview::Playing;
            car->m_sound_preview = playing ? Car::SoundPreview::Playing : Car::SoundPreview::Paused;
            Entity* root = car->GetRootEntity();
            if (Entity* source = root->GetChildByName("sound_engine"))
                if (auto* audio = source->GetComponent<AudioSource>()) audio->SetVolume(playing ? frame.gain : 0.0f);
            if (Entity* source = root->GetChildByName("sound_tire_squeal"))
                if (auto* audio = source->GetComponent<AudioSource>()) audio->SetVolume(playing ? 0.18f : 0.0f);

            // Pausing or dragging must not replay a one-shot or sustain a skid.
            if (seek || !playing)
            {
                pending_impact.store(-1.0f, std::memory_order_relaxed);
                tire_squeal_sound::reset();
            }
            if (!playing) return;
            SetEngine(frame, engine_sound::listener_view::chase, root);
            tire_squeal_sound::set_parameters(frame.squeal, frame.speed, frame.balance);
            if (seek || resume)
                engine_sound::prime();
            else if (frame.starter && !car->m_engine_sound_cranking)
                engine_sound::start();
            if (!seek && frame.impact > 0)
                pending_impact.store(std::clamp(frame.impact / 12.0f, 0.0f, 1.0f), std::memory_order_relaxed);
            car->m_engine_sound_cranking = frame.starter != 0;
        }

        void Restore(Car* car)
        {
            pending_impact.store(-1.0f, std::memory_order_relaxed);
            if (!car || car->m_sound_preview == Car::SoundPreview::Off) return;
            car->m_sound_preview = Car::SoundPreview::Off;
            if (!car->IsViewed() || !car->GetRootEntity()) return;
            if (Entity* source = car->GetRootEntity()->GetChildByName("sound_tire_squeal"))
                if (auto* audio = source->GetComponent<AudioSource>()) audio->SetVolume(0.18f);
            car->m_engine_sound_cranking = car->m_sound_frame.starter != 0;
            car->TickSounds();
            engine_sound::prime();
            tire_squeal_sound::reset();
        }
    }

    void Car::TickSounds()
    {
        if (!m_vehicle_entity || m_sound_preview != SoundPreview::Off)
        {
            return;
        }

        Entity* sound_engine_entity = m_vehicle_entity->GetChildByName("sound_engine");
        Entity* sound_tire_entity   = m_vehicle_entity->GetChildByName("sound_tire_squeal");
        AudioSource* audio_engine   = sound_engine_entity ? sound_engine_entity->GetComponent<AudioSource>() : nullptr;
        AudioSource* audio_tire     = sound_tire_entity ? sound_tire_entity->GetComponent<AudioSource>() : nullptr;
        Physics* physics            = m_vehicle_entity->GetComponent<Physics>();

        // engine sound
        if (IsViewed() && physics && audio_engine)
        {
            car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
            if (!simulation) return;
            float engine_rpm  = CarPhysics::Get(*physics).GetEngineRPM();
            // what the engine is asked for, not the pedal: the brake drives the car in reverse, a clutch shift lifts, a downshift blips
            float throttle    = simulation->get_engine_demand();
            float boost       = CarPhysics::Get(*physics).GetBoostPressure();
            float idle_rpm    = CarPhysics::Get(*physics).GetIdleRPM();
            float redline_rpm = CarPhysics::Get(*physics).GetRedlineRPM();
            float rpm_normalized = std::clamp((engine_rpm - idle_rpm) / (redline_rpm - idle_rpm), 0.0f, 1.0f);

            // the synth reads the effective spec so upgrades are heard, reconfigure only when it changes
            {
                const car::car_preset& preset          = simulation->get_spec();
                const car::active_upgrades& upgrades   = simulation->get_upgrades();
                // the shop sells more stages than some cars list, and a turbo for cars that list none
                auto stage_fraction = [&](const char* part)
                {
                    const int stage     = upgrades.stage(part);
                    const int stage_max = simulation->get_upgrade_stage_max(part);
                    return stage_max > 0 ? std::clamp(static_cast<float>(stage) / static_cast<float>(stage_max), 0.0f, 1.0f) : 0.0f;
                };

                engine_sound::engine_config config;
                config.cylinder_count      = preset.engine_sound_cylinders;
                config.bank_count          = preset.engine_sound_banks;
                config.bank_angle_deg      = preset.engine_bank_angle_deg;
                config.idle_rpm            = preset.engine_idle_rpm;
                config.redline_rpm         = preset.engine_redline_rpm;
                config.max_rpm             = preset.engine_max_rpm;
                config.displacement_l      = preset.engine_displacement_l;
                config.bore_mm             = preset.engine_bore_mm;
                config.stroke_mm           = preset.engine_stroke_mm;
                config.compression_ratio   = preset.engine_compression_ratio;
                config.primary_length_m    = preset.exhaust_primary_length_m;
                config.collector_length_m  = preset.exhaust_collector_length_m;
                config.tailpipe_length_m   = preset.exhaust_tailpipe_length_m;
                config.muffler_level       = preset.exhaust_muffler_level;
                config.intake_runner_length_m = preset.intake_runner_length_m;
                config.intake_valve_duration_deg = preset.intake_valve_duration_deg;
                config.header_evenness     = preset.exhaust_header_evenness;
                config.catalyst_density    = preset.exhaust_catalyst_density;
                config.overrun_fuel        = preset.exhaust_overrun_fuel;
                // tired rings and valves rattle and fire less evenly, in steps so the slow wear does not rebuild the synth all the time
                config.wear                = std::round((1.0f - std::clamp(simulation->get_condition().engine_quality, 0.0f, 1.0f)) * 10.0f) * 0.1f;
                config.combustion_variation = std::min(preset.engine_combustion_variation * (1.0f + 2.0f * config.wear), 0.2f);
                config.crank_inertia = preset.engine_inertia;
                config.turbo_bypass_valve = preset.turbo_bypass_valve;
                config.turbo_enabled       = preset.turbo_enabled && preset.boost_max_pressure > 0.0f;
                config.boost_max_pressure  = preset.boost_max_pressure;
                config.boost_wastegate_rpm = preset.boost_wastegate_rpm;
                config.induction           = static_cast<engine_sound::forced_induction>(preset.forced_induction);
                config.turbo_count         = preset.turbo_count;
                config.supercharger_drive_ratio = preset.supercharger_drive_ratio;
                config.supercharger_lobes  = preset.supercharger_lobes;
                config.valves_per_cylinder = preset.valves_per_cylinder;
                config.camshafts_per_bank  = preset.camshafts_per_bank;
                config.solid_lifters       = preset.solid_lifters;
                config.cam_drive_type      = static_cast<engine_sound::cam_drive>(preset.cam_drive);
                config.injection           = static_cast<engine_sound::fuel_injection>(preset.fuel_injection);
                config.individual_throttle_bodies = preset.individual_throttle_bodies;
                config.air_cooled          = preset.air_cooled;
                config.cooling_fan_ratio   = preset.cooling_fan_ratio;
                config.cooling_fan_blades  = preset.cooling_fan_blades;
                config.catalytic_converter = preset.catalytic_converter;
                config.particulate_filter  = preset.particulate_filter;
                config.crossover           = static_cast<engine_sound::exhaust_crossover>(preset.exhaust_crossover);
                config.exhaust_valve       = preset.exhaust_valve;
                config.gearbox             = static_cast<engine_sound::gearbox_type>(preset.gearbox_type);
                config.electric_motor      = preset.electric_enabled;
                config.motor_pole_pairs    = preset.electric_motor_pole_pairs;
                config.engine_stage        = stage_fraction("engine");
                config.exhaust_stage       = stage_fraction("exhaust");
                config.intake_stage        = stage_fraction("intake");
                config.turbo_stage         = stage_fraction("turbo");
                for (int i = 0; i < car::max_engine_cylinders; i++)
                {
                    config.firing_order[i]  = static_cast<int>(preset.engine_firing_order[i]);
                    config.cylinder_bank[i] = static_cast<int>(preset.engine_cylinder_bank[i]);
                    config.firing_intervals_deg[i] = preset.engine_firing_intervals_deg[i];
                }

                if (!m_engine_sound_configured || config != m_engine_sound_config)
                {
                    engine_sound::configure(config);
                    m_engine_sound_config     = config;
                    m_engine_sound_configured = true;
                }

                if (!audio_engine->IsSynthesisMode())
                {
                    audio_engine->SetSynthesisMode(
                        true,
                        [impact = drive_audio::ImpactVoice{}](float* buffer, int num_samples) mutable
                        {
                            engine_sound::generate(buffer, num_samples, true);
                            impact.Mix(buffer, num_samples);
                        }
                    );
                }
            }

            const car::car_preset& preset = simulation->get_spec();
            float torque_normalized = std::clamp(
                simulation->get_engine_output_torque() /
                std::max(preset.engine_peak_torque, 1.0f),
                0.0f,
                1.5f
            );
            // Keep the intake charge estimate separate from gross combustion
            // torque. A torque cut can occur with the throttle still open.
            float load = std::clamp(
                std::max(throttle, torque_normalized),
                0.0f,
                1.0f
            );

            engine_sound::listener_view view = engine_sound::listener_view::chase;
            if (m_current_view == CarView::Hood)
            {
                view = engine_sound::listener_view::hood;
            }
            else if (m_current_view == CarView::Interior || m_current_view == CarView::Wheel)
            {
                view = engine_sound::listener_view::cabin;
            }

            // closed throttle above idle with the engine being driven by the wheels: the ecu cuts fuel
            const bool overrun = simulation->get_engine_running() && throttle < 0.05f && engine_rpm > idle_rpm + 300.0f && simulation->get_engine_output_torque() <= 0.0f;
            const float gearbox_rpm = simulation->get_gearbox_input_angular_velocity() * 60.0f / (2.0f * math::pi);
            auto& sound = m_sound_frame;
            sound.rpm = engine_rpm;
            sound.throttle = throttle;
            sound.load = load;
            sound.boost = boost;
            sound.torque = simulation->get_engine_output_torque();
            sound.gearbox_rpm = gearbox_rpm;
            sound.gear = static_cast<float>(simulation->get_current_gear()) - 1.0f; // zero is neutral in the synth
            sound.shifting = simulation->get_is_shifting() ? 1.0f : 0.0f;
            sound.limiter = simulation->get_rev_limiter_active() ? 1.0f : 0.0f;
            sound.overrun = overrun ? 1.0f : 0.0f;
            sound.motor_rpm = sound.motor_load = 0.0f;
            if (preset.electric_enabled)
            {
                // the motor sits ahead of the final drive, it turns with the driven wheels
                sound.motor_rpm = fabsf(simulation->get_average_driven_angular_velocity(false)) * preset.final_drive * 60.0f / (2.0f * math::pi);
                sound.motor_load = fabsf(simulation->get_motor_torque()) / std::max(preset.electric_motor_torque, 1.0f);
            }
            drive_audio::SetEngine(sound, view, m_vehicle_entity);

            // the synth already breathes with load, this gain only adds the distance and the body
            const float engine_volume_scale = 1.0f;
            const float effort = std::max(throttle, load);
            float volume = (0.8f + rpm_normalized * 0.1f + effort * 0.1f) * engine_volume_scale;
            sound.gain = volume;
            audio_engine->SetVolume(sound.gain);

            // only a real ignition plays the starter, joining a running engine settles on its live state
            const bool cranking = simulation->get_starter_engaged();
            sound.starter = cranking ? 1.0f : 0.0f;
            if (!audio_engine->IsPlaying())
            {
                if (cranking)
                {
                    engine_sound::start();
                }
                else
                {
                    engine_sound::prime();
                }
                audio_engine->StartSynthesis();
            }
            else if (cranking && !m_engine_sound_cranking)
            {
                engine_sound::start();
            }
            m_engine_sound_cranking = cranking;
        }
        else if (!IsViewed() && audio_engine && audio_engine->IsPlaying())
        {
            audio_engine->StopSynthesis();
        }

        // tire squeal
        if (audio_tire && physics && IsViewed())
        {
            float speed_kmh = physics->GetLinearVelocity().Length() * 3.6f;

            float contact_speed = 0.0f;
            float power_squared = 0.0f;
            float weighted_pan = 0.0f;
            car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
            Camera* camera = World::GetCamera();

            for (int i = 0; i < 4 && simulation; i++)
            {
                WheelIndex wheel = static_cast<WheelIndex>(i);
                if (!CarPhysics::Get(*physics).IsWheelGrounded(wheel))
                {
                    continue;
                }

                const car::wheel& state = simulation->get_wheel_state(i);
                float tread_speed = fabsf(CarPhysics::Get(*physics).GetWheelAngularVelocity(wheel)) * simulation->get_wheel_effective_radius(i);
                contact_speed = std::max(contact_speed, std::max(speed_kmh / 3.6f, tread_speed));

                // rubber only sings on a hard paved surface, loose ground scrubs instead
                float surface = 0.0f;
                if (state.contact_surface == car::surface_asphalt || state.contact_surface == car::surface_concrete)
                {
                    surface = 1.0f;
                }
                else if (state.contact_surface == car::surface_wet_asphalt)
                {
                    surface = 0.35f;
                }

                // onset sits at the force peak: below it the patch still grips, past it the tread slides
                float onset = std::clamp((state.friction_use - 0.8f) / 0.17f, 0.0f, 1.0f);
                onset = onset * onset * (3.0f - 2.0f * onset);

                // friction power against a full grip slide at about 3 m/s, so four sliding tires outsing one
                float reference = std::max(state.tire_load, 500.0f) * 3.0f;
                float power = std::clamp(state.slip_power / reference, 0.0f, 1.5f) * onset * surface;
                power_squared += power * power;

                if (camera)
                {
                    math::Vector3 to_wheel = (CarPhysics::Get(*physics).GetWheelContactPoint(wheel) - camera->GetEntity()->GetPosition()).Normalized();
                    weighted_pan += power * power * math::Vector3::Dot(to_wheel, camera->GetEntity()->GetRight());
                }
            }
            float target_intensity = std::clamp(sqrtf(power_squared), 0.0f, 1.0f);
            // lean toward the sliding side, exaggerated a little since the wheels sit close together
            float balance = power_squared > 1e-6f ? std::clamp(weighted_pan / power_squared * 2.0f, -1.0f, 1.0f) : 0.0f;

            // Keep the viewed car's stream bound across slips. Binding an SDL
            // stream takes the device lock, and a first skid can occur mid-frame.
            // The synth owns the release envelope and skips silent blocks.
            float speed_normalized = std::clamp(contact_speed / 55.0f, 0.0f, 1.0f);
            m_sound_frame.squeal = target_intensity;
            m_sound_frame.speed = speed_normalized;
            m_sound_frame.balance = balance;
            tire_squeal_sound::set_parameters(target_intensity, speed_normalized, balance);
            if (!audio_tire->IsSynthesisMode())
            {
                audio_tire->SetSynthesisMode(true, [](float* buffer, int num_samples)
                {
                    tire_squeal_sound::generate(buffer, num_samples, true);
                });
            }
            if (!audio_tire->IsPlaying())
            {
                tire_squeal_sound::reset();
                audio_tire->SetVolume(0.18f);
                audio_tire->StartSynthesis();
            }
        }
        else if (audio_tire && audio_tire->IsPlaying())
        {
            audio_tire->StopSynthesis();
        }
    }

    void Car::TickChaseCamera()
    {
        if (!IsViewed() || m_camera_scripted || m_current_view != CarView::Chase || !m_vehicle_entity || !default_camera)
        {
            return;
        }

        Entity* camera = default_camera->GetChildByName("component_camera");
        if (!camera)
        {
            camera = m_vehicle_entity->GetChildByName("component_camera");
            if (!camera)
            {
                camera = m_body_entity->GetChildByName("component_camera");
            }
            if (camera)
            {
                camera->SetParent(default_camera);
                m_chase_camera = {};
            }
        }

        if (!camera)
        {
            return;
        }

        Physics* car_physics = m_vehicle_entity->GetComponent<Physics>();
        const math::Vector3 velocity = car_physics ? car_physics->GetLinearVelocity() : math::Vector3(0.0f);
        m_chase_camera.Update(m_vehicle_entity->GetPosition(), m_vehicle_entity->GetForward(), velocity,
            static_cast<float>(Timer::GetDeltaTimeRealSec()), PhysicsWorld::GetStepStatistics().simulated_seconds,
            Engine::IsPlayingUnpaused() ? static_cast<float>(Timer::GetDeltaTimeSec()) : 0.0f, m_camera_road,
            m_camera_shake, m_camera_speed_effects);

        camera->SetPosition(m_chase_camera.position);
        if (Camera* camera_component = camera->GetComponent<Camera>())
            camera_component->SetFovHorizontalDeg(m_chase_camera.fov_deg);
        const math::Vector3 look_direction = (m_chase_camera.look_at - m_chase_camera.position).Normalized();
        const math::Quaternion roll = math::Quaternion::FromAxisAngle(math::Vector3::Forward, m_chase_camera.roll);
        camera->SetRotation((math::Quaternion::FromLookRotation(look_direction, math::Vector3::Up) * roll).Normalized());
    }

    void Car::TickCameraVibration()
    {
        Physics* physics = IsViewed() && m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
        auto* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!simulation || !Engine::IsPlayingUnpaused())
        {
            return; // a paused camera holds the pose it stopped in
        }

        car_camera::VibrationInput input;
        input.position    = m_vehicle_entity->GetPosition();
        input.velocity    = physics->GetLinearVelocity();
        input.right       = m_vehicle_entity->GetRight();
        input.up          = m_vehicle_entity->GetUp();
        input.forward     = m_vehicle_entity->GetForward();
        input.velocity_dt = PhysicsWorld::GetStepStatistics().simulated_seconds;

        input.abs         = simulation->is_abs_active_any();

        m_camera_road = 0.0f;
        const float travel = simulation->get_suspension_travel();
        for (int i = 0; i < 4; i++)
        {
            input.compression[i] = simulation->get_wheel_compression(i) * travel;
            input.grounded[i]    = simulation->is_wheel_grounded(i);
            switch (simulation->get_wheel_surface(i))
            {
                case car::surface_gravel:   input.roughness[i] = 1.00f; break;
                case car::surface_dirt:     input.roughness[i] = 0.70f; break;
                case car::surface_grass:    input.roughness[i] = 0.55f; break;
                case car::surface_concrete: input.roughness[i] = 0.14f; break;
                case car::surface_ice:      input.roughness[i] = 0.04f; break;
                default:                    input.roughness[i] = 0.10f; break;
            }
            m_camera_road += input.grounded[i] ? input.roughness[i] * 0.25f : 0.0f;
        }
        m_camera_road *= std::clamp(input.velocity.Length() / 24.0f, 0.0f, 1.0f);

        m_camera_vibration.Update(input, static_cast<float>(Timer::GetDeltaTimeSec()));
    }

    void Car::TickMountedCamera()
    {
        if (!IsViewed() || m_camera_scripted || m_current_view == CarView::Chase || !m_body_entity)
        {
            return;
        }

        Entity* camera = FindCameraEntity();
        Entity* mount  = m_current_view == CarView::Wheel || m_visualization_preset != CarVisualizationPreset::Full ? m_vehicle_entity : m_body_entity;
        if (!camera || !mount || camera->GetParent() != mount)
        {
            return;
        }

        const bool interior = m_current_view == CarView::Interior;
        math::Vector3 offset(0.0f);
        math::Vector3 angle(0.0f);
        if (m_camera_shake)
        {
            offset = m_camera_vibration.body_offset;
            angle  = m_camera_vibration.body_angle;
            if (interior)
            {
                offset += m_camera_vibration.head_offset;
                angle  += m_camera_vibration.head_angle;
            }
        }

        // the body is yawed and scaled into the vehicle frame, undo both so the camera moves and turns about the car's own axes
        const math::Quaternion to_mount = mount == m_body_entity ? m_body_entity->GetRotationLocal().Inverse() : math::Quaternion::Identity;
        const math::Vector3 scale       = mount == m_body_entity ? m_body_entity->GetScaleLocal() : math::Vector3::One;
        const math::Quaternion rest     = to_mount.Inverse() * m_camera_mount_rotation;
        if (interior)
        {
            const float turn  = std::clamp(m_interior_look_yaw, -interior_neck_yaw_max, interior_neck_yaw_max);
            const float down  = std::clamp(m_interior_look_pitch / interior_look_pitch_down_max, 0.0f, 1.0f);
            const float reach = interior_neck_to_eye + interior_look_down_lean * down * down * (3.0f - 2.0f * down);
            offset           += rest * math::Vector3(sinf(turn) * reach, 0.0f, cosf(turn) * reach - interior_neck_to_eye);
        }
        const math::Vector3 local       = to_mount * offset;
        const auto unscale              = [](float value, float by) { return fabsf(by) > 1e-4f ? value / by : value; };
        camera->SetPositionLocal(m_camera_mount_position + math::Vector3(unscale(local.x, scale.x), unscale(local.y, scale.y), unscale(local.z, scale.z)));

        // shaking happens in the car's frame, the driver's own head turn comes after it
        const math::Quaternion shake = math::Quaternion::FromYawPitchRoll(angle.y, angle.x, angle.z);
        const math::Quaternion look  = interior
            ? math::Quaternion::FromAxisAngle(math::Vector3::Up, m_interior_look_yaw) * math::Quaternion::FromAxisAngle(math::Vector3::Right, m_interior_look_pitch)
            : math::Quaternion::Identity;
        camera->SetRotationLocal((to_mount * shake * rest * look).Normalized());
    }

    void Car::TickEnterExit()
    {
        if (
            !Engine::IsFlagSet(EngineMode::Playing) ||
            !m_is_drivable ||
            m_externally_controlled
        )
        {
            return;
        }

        // keyboard: O swings the doors and lids of a parked car, from the seat or standing next to it
        if (!m_openings.empty() && Input::GetKeyDown(KeyCode::O) && (m_is_occupied || IsPlayerInRange()))
        {
            Physics* physics = m_vehicle_entity ? m_vehicle_entity->GetComponent<Physics>() : nullptr;
            if (!physics || physics->GetLinearVelocity().Length() * 3.6f < 5.0f)
            {
                ToggleOpenings();
            }
        }

        // keyboard: E, gamepad: west button (X on xbox, square on playstation)
        // halfway through a scripted way in or out the key waits, a car whose script owns entry only gets asked
        if (!m_camera_scripted && (Input::GetKeyDown(KeyCode::E) || (Input::GetKeyDown(KeyCode::Button_West) && !road_race::ConsumesCarInput())))
        {
            // The door script lives on the body and cannot answer while it is hidden.
            const bool scripted = m_entry_scripted && m_visualization_preset == CarVisualizationPreset::Full;
            if (m_is_occupied)
            {
                // don't allow exit if car is moving too fast
                const float max_exit_speed_kmh = 5.0f;
                if (m_vehicle_entity)
                {
                    if (Physics* physics = m_vehicle_entity->GetComponent<Physics>())
                    {
                        float speed_kmh = physics->GetLinearVelocity().Length() * 3.6f;
                        if (speed_kmh > max_exit_speed_kmh)
                        {
                            return;
                        }
                    }
                }

                if (scripted)
                {
                    m_exit_requested = true;
                }
                else
                {
                    Exit();
                }
            }
            else if (IsPlayerInRange())
            {
                if (scripted)
                {
                    m_enter_requested = true;
                }
                else
                {
                    Enter();
                }
            }
        }
    }

    void Car::TickViewSwitch()
    {
        if (!IsViewed() || m_camera_scripted)
        {
            return;
        }

        // triangle for view change (gran turismo style)
        if (Input::GetKeyDown(KeyCode::V) || Input::GetKeyDown(KeyCode::Button_North))
        {
            CycleView();
        }
    }

    void Car::TickSummon()
    {
        if (m_externally_controlled)
        {
            return;
        }
        if (Input::IsBlockedByUi())
        {
            return;
        }
        if (!Input::GetKeyDown(KeyCode::H) && !Input::GetKeyDown(KeyCode::DPad_Down))
        {
            return;
        }

        Entity* owner = m_vehicle_entity ? m_vehicle_entity->GetParent() : nullptr;
        if (!owner || !owner->GetComponent<CarReset>())
        {
            return;
        }

        SummonToPlayer();
    }

    void Car::TickCarPicker()
    {
        if (!Engine::IsFlagSet(EngineMode::Playing) || !m_is_drivable || m_cinematic)
        {
            return;
        }

        // one car draws the race hud and car list per frame: the viewed car while viewing, on foot the first drivable car
        Car* viewed = GetViewed();
        bool is_hud_owner = false;
        if (viewed)
        {
            is_hud_owner = (viewed == this);
        }
        else
        {
            Car* owner = nullptr;
            for (Car* car : GetAll())
            {
                if (car && car->m_is_drivable && car->GetRootEntity() && car->GetRootEntity()->GetActive())
                {
                    owner = car;
                    break;
                }
            }
            is_hud_owner = (owner == this);
        }
        if (!is_hud_owner)
        {
            return;
        }

        // Live race leaderboard & difficulty switcher is always available while RaceDriver cars are active
        Car* race_chosen = car_hud::draw_race_hud(viewed);
        if (race_chosen && race_chosen != viewed)
        {
            race_chosen->SetShowTelemetry(viewed ? viewed->GetShowTelemetry() : false);
            if (race_chosen->IsExternallyControlled())
            {
                race_chosen->Spectate();
            }
            else
            {
                race_chosen->Enter();
            }
            return;
        }

        if (viewed)
        {
            s_car_picker_on_foot = false;
            if (!m_show_telemetry)
            {
                return;
            }
        }
        else
        {
            if (Input::GetKeyDownUnblocked(KeyCode::F3) || Input::GetKeyDown(KeyCode::Touchpad))
            {
                s_car_picker_on_foot = !s_car_picker_on_foot;
            }
            if (!s_car_picker_on_foot)
            {
                return;
            }
        }

        Car* chosen = viewed ? car_hud::draw_telemetry_hud(viewed, m_vehicle_entity->GetComponent<Physics>()) :
            car_hud::draw_car_picker();
        if (!chosen || chosen == viewed)
        {
            return;
        }

        // the list stays open on the new car so switching again is one more click
        chosen->SetShowTelemetry(true);
        if (chosen->IsExternallyControlled())
        {
            chosen->Spectate();
        }
        else
        {
            chosen->Enter();
        }
    }
}
