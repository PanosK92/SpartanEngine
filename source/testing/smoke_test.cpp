/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================================
#include "pch.h"
#include "smoke_test.h"
#include "../core/engine.h"
#include "../core/timer.h"
#include "../core/window.h"
#include "../world/environment/environment.h"
#include "../world/roads/road_vertical_profile.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include "../logging/log.h"
#include "../rendering/renderer.h"
#include "../rendering/materials/material.h"
#include "../resource/import/image_importer.h"
#include "../resource/i_resource.h"
#include "../rhi/shader.h"
#include "../rhi/compiler.h"
#include "../rhi/pipeline.h"
#include "../rhi/input_layout.h"
#include "../rhi/texture.h"
#include "../rhi/buffer.h"
#include "../rhi/command_list.h"
#include "../rhi/device.h"
#include "../rhi/swap_chain.h"
#include "../../data/shaders/shared_lighting.h"
#include "../world/world.h"
#include "../world/entity.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/render.h"
#include "../world/components/physics.h"
#include "../physics/physics_world.h"
#include "../car/car_simulation.h"
#include <physx/PxPhysicsAPI.h>
#include "../file_system/file_system.h"
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>
#include <atomic>
#include <filesystem>
//===========================================

namespace spartan
{
    bool SmokeTest::m_delayed_tests_pending = false;
    uint32_t SmokeTest::m_test_count = 0;
    uint32_t SmokeTest::m_passed_count = 0;
    std::string SmokeTest::m_error;
    bool SmokeTest::m_all_tests_passed = true;
    double SmokeTest::m_start_time_ms = 0.0;

    namespace
    {
        Entity* test_camera = nullptr;
        Entity* test_light = nullptr;
        Entity* test_cube = nullptr;
        uint64_t previous_camera_id = 0, setup_frame = 0;
        bool render_test_ready = false;
        int play_test_stage = 0;
        uint64_t parent_id = 0, child_id = 0, deleted_id = 0, spawned_id = 0;
        double play_test_start = 0.0;
        std::string failures;

    }

    void SmokeTest::Initialize()
    {
        SP_SUBSCRIBE_TO_EVENT(EventType::RendererOnFirstFrameCompleted, SP_EVENT_HANDLER_STATIC(OnFirstFrameCompleted));
    }

    void SmokeTest::Shutdown()
    {

    }

    void SmokeTest::OnFirstFrameCompleted()
    {
        if (Engine::HasArgument("-ci_test"))
        {
            RunInitialTests();
        }
    }

    void SmokeTest::Tick()
    {
        if (!m_delayed_tests_pending)
        {
            return;
        }

        if (play_test_stage && Timer::GetTimeMs() - play_test_start > 60000.0)
        {
            m_delayed_tests_pending = false;
            RunTest("World.PlayRestore", [](std::string& error) { error = "Play restoration timed out"; return false; });
            RunDelayedTests();
            return;
        }
        if (World::IsLoadingFromFile() || World::IsPlayBooting()) return;
        if (play_test_stage == 1)
        {
            Entity* parent = World::CreateEntity(); parent_id = parent->GetObjectId();
            Entity* child = World::CreateEntity(); child_id = child->GetObjectId();
            child->SetParent(parent);
            child->SetPositionLocal(math::Vector3(1, 2, 3));
            child->AddComponent<Light>()->SetIntensity(1180.0f);
            Entity* deleted = World::CreateEntity(); deleted_id = deleted->GetObjectId();
            deleted->SetObjectName("play_restore_deleted");
            Engine::SetFlag(EngineMode::Playing, true);
            play_test_stage = 2;
            return;
        }
        if (play_test_stage == 2)
        {
            if (Entity* child = World::GetEntityById(child_id))
            {
                child->SetParent(nullptr);
                child->SetPositionLocal(math::Vector3(9, 8, 7));
                child->SetActive(false);
                child->GetComponent<Light>()->SetIntensity(25.0f);
            }
            World::RemoveEntity(World::GetEntityById(deleted_id));
            spawned_id = World::CreateEntity()->GetObjectId();
            play_test_stage = 3;
            return;
        }
        if (play_test_stage == 3)
        {
            // Allow the previous frame's deletion to be committed before stopping.
            Engine::SetFlag(EngineMode::Playing, false);
            play_test_stage = 4;
            return;
        }
        if (play_test_stage == 4)
        {
            RunTest("World.PlayRestore", Test_PlayRestore);
            for (uint64_t id : {child_id, parent_id, deleted_id, spawned_id})
                if (Entity* entity = World::GetEntityById(id)) World::RemoveEntity(entity);
            play_test_stage = 0;
            m_delayed_tests_pending = false;
            RunDelayedTests();
            return;
        }

        Material* standard_material = Renderer::GetStandardMaterial().get();
        if (!test_camera && standard_material && standard_material->GetResourceState() >= ResourceState::PreparedForGpu)
        {
            if (Entity* previous = World::GetActiveCameraOverride()) previous_camera_id = previous->GetObjectId();
            test_camera = CreateTestCamera("SmokeTest_Camera", math::Vector3(0.0f, 10.0f, -5.0f));
            test_light = CreateTestLight("SmokeTest_Light", math::Vector3(0.0f, 10.0f, 0.0f), 0.0f);
            test_cube = CreateTestCube("SmokeTest_Cube", math::Vector3(0.0f, 10.0f, 0.0f));
            auto material = std::make_shared<Material>();
            material->SetObjectName("smoke_test_green");
            material->SetColor(Color(0.0f, 1.0f, 0.0f, 1.0f));
            // Full strength is 100,000 nits; keep this fixture below tonemapper saturation.
            material->SetProperty(MaterialProperty::EmissiveFromAlbedo, 0.002f);
            test_cube->GetComponent<Render>()->SetMaterial(material);
            World::SetActiveCamera(test_camera);
            setup_frame = Renderer::GetFrameNumber();
            return;
        }
        if (test_cube && test_cube->GetComponent<Render>()->GetMaterial()->GetResourceState() < ResourceState::PreparedForGpu)
            setup_frame = Renderer::GetFrameNumber();
        // The editor can render its first UI frame while scene shaders are still queued.
        for (const auto& shader : Renderer::GetShaders())
            if (shader && !shader->IsCompiled()) setup_frame = Renderer::GetFrameNumber();
        if (!RHI_Compiler::Pipelines().IsIdle()) setup_frame = Renderer::GetFrameNumber();
        render_test_ready = test_camera && Renderer::GetFrameNumber() >= setup_frame + 8;
        if (render_test_ready || Timer::GetTimeMs() - m_start_time_ms > 60000.0)
        {
            RunTest("Render.BasicCube", Test_Render_BasicCube);
            World::SetActiveCamera(World::GetEntityById(previous_camera_id));
            for (Entity* entity : {test_cube, test_light, test_camera}) if (entity) World::RemoveEntity(entity);
            test_cube = test_light = test_camera = nullptr;
            Engine::SetFlag(EngineMode::Playing, false);
            play_test_stage = 1;
            play_test_start = Timer::GetTimeMs();
        }
    }

    void SmokeTest::RunTest(const char* name, bool (*test_func)(std::string&))
    {
        m_test_count++;
        m_error.clear();
        SP_LOG_INFO("Running: %s...", name);

        if (test_func(m_error))
        {
            m_passed_count++;
            SP_LOG_INFO("  ✓ PASSED: %s", name);
        }
        else
        {
            m_all_tests_passed = false;
            failures += std::string(name) + ": " + m_error + "\n";
            SP_LOG_ERROR("  ✗ FAILED: %s - %s", name, m_error.c_str());
        }
    }

    void SmokeTest::RunInitialTests()
    {
        SP_LOG_INFO("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
        SP_LOG_INFO("Starting Smoke Tests...");
        SP_LOG_INFO("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
        m_start_time_ms = Timer::GetTimeMs();
        m_test_count = 0;
        m_passed_count = 0;
        m_error.clear();
        m_all_tests_passed = true;
        failures.clear();

        RunTest("Render.PixelValidation", [](std::string& error)
        {
            uint16_t pixel[4] = {0, 0, 0, 0x3c00}; // opaque black must fail
            bool valid = !ValidateCenterPixel(pixel, 1, 1, 16, 4);
            pixel[0] = pixel[1] = pixel[2] = 0x3c00; // white must fail
            valid &= !ValidateCenterPixel(pixel, 1, 1, 16, 4);
            pixel[0] = pixel[2] = 0; // green must pass
            valid &= ValidateCenterPixel(pixel, 1, 1, 16, 4);
            pixel[1] = 0x7e00; // NaN must fail
            valid &= !ValidateCenterPixel(pixel, 1, 1, 16, 4);
            if (!valid) error = "Pixel validation accepted invalid output or rejected green";
            return valid;
        });
        RunTest("Render.Photometry", [](std::string& error)
        {
            Entity* entity = World::CreateEntity();
            Camera* camera = entity->AddComponent<Camera>();
            camera->SetExposureMode(CameraExposureMode::manual);
            camera->SetAperture(4.0f);
            camera->SetShutterSpeed(1.0f / 64.0f);
            camera->SetIso(100.0f);
            const float exposure = camera->GetExposure();
            const float metered = lighting::lighting_exposure_from_ev100(lighting::lighting_meter_ev100(128.0f));
            bool valid = std::abs(exposure * 1.2f * 1024.0f - 1.0f) < 1e-5f && std::abs(exposure - metered) < 1e-8f;
            camera->SetIso(200.0f);
            valid &= std::abs(camera->GetExposure() - 2.0f * exposure) < 1e-8f;
            if (!valid) error = "Manual and metered EV100 calibration disagree";

            Light* light = entity->AddComponent<Light>();
            light->SetLightType(LightType::Point);
            light->SetIntensity(400.0f * math::pi); // 100 cd
            valid &= std::abs(light->GetIlluminanceAt(2.0f) - 25.0f) < 0.001f;
            light->SetLightType(LightType::Area);
            light->SetAreaWidth(2.0f);
            light->SetAreaHeight(1.0f);
            light->SetIntensity(200.0f * math::pi); // 100 cd/m²
            valid &= std::abs(light->GetIntensityRadiometric() * lighting::lighting_luminous_efficacy - 100.0f) < 0.001f;
            valid &= std::abs(light->GetIlluminanceAt(0.0f) - 100.0f * math::pi) < 0.001f;
            if (!valid && error.empty()) error = "Light flux or illuminance conversion failed";
            World::RemoveEntity(entity);
            return valid;
        });
        RunTest("Road.VerticalProfile", [](std::string& error)
        {
            using namespace road_vertical_profile;
            // Tight cut budgets used to reintroduce the unsmoothed peak after filtering.
            // Exercise both signs, uneven sampling, a seam crest and long flat approaches.
            for (bool closed : {false, true})
            for (float sign : {-1.0f, 1.0f})
            {
                std::vector<float> spans, heights, floor;
                double distance = 0.0;
                for (size_t i = 0; i < 1201; ++i)
                {
                    if (i) { spans.push_back(i % 2 ? 0.75f : 1.25f); distance += spans.back(); }
                    const double d = closed ? std::min(distance, 1200.0 - distance) : std::abs(distance - 600.0);
                    const float height = static_cast<float>(sign * std::max(0.0, 12.0 - d * 0.12));
                    heights.push_back(height);
                    floor.push_back(height - 0.05f);
                }
                RoundAboveFloor(heights, floor, spans, 160.0, closed);
                double previous_grade = 0.0;
                for (size_t i = 0; i < heights.size(); ++i)
                {
                    if (!std::isfinite(heights[i]) || heights[i] < floor[i] - 0.0001f)
                    { error = "Rounded road violated terrain clearance"; return false; }
                    if (!i) continue;
                    const double grade = (heights[i] - heights[i - 1]) / spans[i - 1];
                    if (std::abs(grade) > 0.1201)
                    { error = "Rounded road exceeded the grade limit"; return false; }
                    if (i > 1 && std::abs(grade - previous_grade) / ((spans[i - 1] + spans[i - 2]) * 0.5) > max_curvature + 0.00002)
                    { error = "Rounded road has an abrupt vertical bend"; return false; }
                    previous_grade = grade;
                }
                if (closed)
                {
                    const double first = (heights[1] - heights[0]) / spans.front();
                    const double last = (heights.back() - heights[heights.size() - 2]) / spans.back();
                    if (heights.front() != heights.back() || std::abs(first - last) / ((spans.front() + spans.back()) * 0.5) > max_curvature + 0.00002)
                    { error = "Closed road has a height or grade seam"; return false; }
                }
                else if (std::abs(heights.front()) > 0.0001f || std::abs(heights.back()) > 0.0001f)
                { error = "Local crest lifted distant flat road"; return false; }
            }
            // Expanded flat decks must survive the final filter exactly: road and junction
            // collision surfaces meet at the same height, with a horizontal approach.
            std::vector<float> spans(600, 1.0f), heights(601);
            for (size_t i = 0; i < heights.size(); ++i)
                heights[i] = 200.0f + std::clamp((static_cast<float>(i) - 200.0f) * 0.1f, 0.0f, 20.0f);
            Round(heights, spans, 100.0, false);
            if (std::abs(heights[100] - 200.0f) > 0.0001f || std::abs(heights[500] - 220.0f) > 0.0001f ||
                std::abs(heights[101] - heights[100]) > 0.0001f || std::abs(heights[500] - heights[499]) > 0.0001f)
            { error = "Junction smoothing moved the deck or retained a grade kink"; return false; }
            // Filtering a flat short loop with a wider kernel must stay finite and flat.
            spans.assign(4, 1.0f); heights.assign(5, 1500.0f);
            Round(heights, spans, 160.0, true);
            for (float h : heights)
                if (h != 1500.0f) { error = "Short periodic road changed elevation"; return false; }
            return true;
        });
        RunTest("Material.AlphaCoverage", [](std::string& error)
        {
            auto color = std::make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 4, 4, 1, 1, RHI_Format::R8G8B8A8_Unorm,
                RHI_Texture_Srv | RHI_Texture_Transparent, "alpha_coverage");
            color->AllocateMip();
            auto& pixels = color->GetMip(0, 0)->bytes;
            std::fill(pixels.begin(), pixels.end(), std::byte{180});
            color->PrepareForGpu();

            Material material;
            material.SetTexture(MaterialTextureType::Color, color.get(), 0, false);
            if (!material.UsesAlphaMask() || material.IsAlphaTested())
            {
                error = "Uniform alpha above the cutoff should retain decal coverage without clipping";
                return false;
            }
            material.SetPropertyRuntime(MaterialProperty::AlphaCutoff, 180.0f / 255.0f);
            if (!material.IsAlphaTested())
            {
                error = "Alpha equal to the cutoff must still be tested";
                return false;
            }
            material.SetPropertyRuntime(MaterialProperty::AlphaCutoff, 0.6f);
            material.SetPropertyRuntime(MaterialProperty::IsHair, 1.0f);
            if (!material.IsAlphaTested())
            {
                error = "Hair must retain stochastic coverage";
                return false;
            }

            if (RHI_Device::Caps().bc_compression)
            {
                auto mask = std::make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 4, 4, 1, 2, RHI_Format::BC3_Unorm,
                    RHI_Texture_Srv | RHI_Texture_Transparent, "alpha_coverage_bc3");
                for (uint32_t mip = 0; mip < 2; ++mip)
                {
                    mask->AllocateMip();
                    auto& block = mask->GetMip(0, mip)->bytes;
                    block[0] = block[1] = std::byte{180};
                }
                // The smaller mip selects explicit zero despite both endpoints passing.
                mask->GetMip(0, 1)->bytes[2] = std::byte{6};
                mask->PrepareForGpu();
                material.SetPropertyRuntime(MaterialProperty::IsHair, 0.0f);
                material.SetTexture(MaterialTextureType::Color, mask.get(), 0, false);
                if (!material.IsAlphaTested())
                {
                    error = "BC3 cutout in a lower mip was classified opaque";
                    return false;
                }
            }
            return true;
        });
        RunTest("Material.CarFinishes", [](std::string& error)
        {
            Material material;
            material.SetProperty(MaterialProperty::TextureTilingX, 3.0f);
            material.SetProperty(MaterialProperty::TextureTilingY, 2.0f);
            material.ApplyPaintPreset(MaterialPaintPreset::Metallic, Color(0.42f, 0.012f, 0.008f, 1.0f), false);
            if (material.GetProperty(MaterialProperty::FlakeStrength) <= 0 ||
                material.GetProperty(MaterialProperty::Clearcoat) <= 0 ||
                material.GetProperty(MaterialProperty::TextureTilingX) != 3.0f ||
                material.GetProperty(MaterialProperty::TextureTilingY) != 2.0f)
            {
                error = "Metallic paint lost its layers or authored UV tiling";
                return false;
            }
            for (auto preset : {MaterialSurfacePreset::GlassClear, MaterialSurfacePreset::GlassTinted,
                MaterialSurfacePreset::HeadlightLens, MaterialSurfacePreset::TaillightLens})
            {
                material.SetProperty(MaterialProperty::AlphaBlend, 1.0f);
                material.ApplySurfacePreset(preset, false);
                if (material.GetProperty(MaterialProperty::AlphaBlend) != 0 ||
                    material.GetProperty(MaterialProperty::Clearcoat) != 0)
                {
                    error = "Glass retained alpha blending or a duplicate dielectric coat";
                    return false;
                }
            }
            return true;
        });
        RunTest("World.EnvironmentWeather", Test_EnvironmentWeather);
        RunTest("Physics.VehicleModeTransitions", [](std::string& error)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            for (const char* path : {"models/cars/porsche_911_gt3/porsche_911_gt3.car", "models/cars/ferrari_laferrari/ferrari_laferrari.car"})
            {
                const auto* definition = car::load_car_file(path);
                if (!definition) { error = std::string("Missing fixture: ") + path; return false; }
                car::Simulation simulation;
                simulation.load_car(definition->performance);
                car::setup_params params;
                params.physics = static_cast<physx::PxPhysics*>(PhysicsWorld::GetPhysics());
                params.scene = static_cast<physx::PxScene*>(PhysicsWorld::GetScene());
                if (!simulation.setup(params)) { error = "Vehicle fixture setup failed"; return false; }
                auto check = [&](bool active, bool mechanism)
                {
                    physx::PxU32 position, velocity;
                    auto* body = simulation.get_body();
                    body->getSolverIterationCounts(position, velocity);
                    if (position != (mechanism ? car::suspension_position_iterations : 4) ||
                        velocity != (mechanism ? car::suspension_velocity_iterations : 1) ||
                        body->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION) != !active)
                        return false;
                    const auto& assembly = simulation.get_multibody_state();
                    for (int i = 0; i < assembly.actor_count; ++i)
                        if (assembly.actors[i]->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION) != !(active && mechanism))
                            return false;
                    return true;
                };
                bool valid = check(true, true);
                simulation.set_mechanism_simulation_enabled(false);
                valid &= check(true, false);
                simulation.set_simulation_enabled(false);
                valid &= check(false, false);
                const physx::PxVec3 disabled_pos = simulation.get_body()->getGlobalPose().p;
                {
                    // Disabling a vehicle must remove its chassis shapes from the scene query pruner immediately.
                    physx::PxSweepBuffer hit;
                    const physx::PxQueryFilterData dynamic_filter(physx::PxQueryFlag::eDYNAMIC);
                    if (params.scene->sweep(physx::PxSphereGeometry(0.25f), physx::PxTransform(disabled_pos + physx::PxVec3(0.0f, 3.0f, 0.0f)), physx::PxVec3(0.0f, -1.0f, 0.0f), 6.0f, hit, physx::PxHitFlag::ePOSITION, dynamic_filter) && hit.block.actor == simulation.get_body())
                    {
                        error = std::string("Disabled vehicle remained in scene query pruner: ") + path;
                        return false;
                    }
                }
                simulation.set_simulation_enabled(true);
                valid &= check(true, false); // Reactivation must not silently enable suspension.
                valid &= simulation.rebuild_multibody();
                valid &= check(true, false); // Rebuild must preserve both budget and disabled actors.
                simulation.set_simulation_enabled(false);
                simulation.set_mechanism_simulation_enabled(true);
                valid &= check(false, true);
                simulation.set_simulation_enabled(true);
                valid &= check(true, true);
                // Releasing a vehicle while disabled must not leak a dangling actor pointer in the scene query pruner.
                simulation.set_simulation_enabled(false);
                const physx::PxVec3 released_pos = simulation.get_body()->getGlobalPose().p;
                simulation.destroy();
                {
                    physx::PxSweepBuffer hit;
                    const physx::PxQueryFilterData dynamic_filter(physx::PxQueryFlag::eDYNAMIC);
                    if (params.scene->sweep(physx::PxSphereGeometry(0.25f), physx::PxTransform(released_pos + physx::PxVec3(0.0f, 3.0f, 0.0f)), physx::PxVec3(0.0f, -1.0f, 0.0f), 6.0f, hit, physx::PxHitFlag::ePOSITION, dynamic_filter) && hit.block.actor)
                    {
                        error = std::string("Released disabled vehicle leaked into scene query pruner: ") + path;
                        return false;
                    }
                }
                if (!valid) { error = std::string("Vehicle mode invariant failed: ") + path; return false; }
            }
            return true;
        });
        RunTest("Physics.TuningAndMaintenance", [](std::string& error)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            const auto* definition = car::load_car_file("models/cars/ferrari_laferrari/ferrari_laferrari.car");
            if (!definition) { error = "Missing tuning test car"; return false; }
            car::Simulation simulation;
            simulation.load_car(definition->performance);
            car::setup_params params;
            params.physics = static_cast<physx::PxPhysics*>(PhysicsWorld::GetPhysics());
            params.scene = static_cast<physx::PxScene*>(PhysicsWorld::GetScene());
            if (!simulation.setup(params)) { error = "Tuning test setup failed"; return false; }
            auto check = [&](bool valid, const char* message)
            {
                if (!valid) error = message;
                return valid;
            };
            if (!check(!simulation.set_upgrade_stage("suspension", 1), "Unconfigured simulation accepted an upgrade")) return false;
            // A synthetic catalogue exercises application and persistence without loading a game or a Lua state.
            car::tuning_profile fixture;
            fixture.parts = {{"suspension", 1}, {"lsd", 1}, {"transmission", 1}, {"tires", 4, {}, true},
                             {"supercharger", 1}, {"nitrous", 1}, {"torque_controller", 1}};
            fixture.settings = {
                {"spring_front", "", "suspension", 1, 3, 0.1f, 1, &car::car_preset::front_spring_freq},
                {"bump", "", "suspension", 0, 2, 0.1f, 1, &car::car_preset::damping_bump_ratio},
                {"ride_front", "", "suspension", -0.1f, 0.1f, 0.01f, 1, &car::car_preset::ride_offset_front},
                {"camber_front", "", "suspension", -0.1f, 0.1f, 0.01f, 1, &car::car_preset::front_camber},
                {"lsd_accel", "", "lsd", 0, 1, 0.1f, 1, &car::car_preset::lsd_lock_ratio_accel},
                {"lsd_decel", "", "lsd", 0, 1, 0.1f, 1, &car::car_preset::lsd_lock_ratio_decel},
                {"gear_1", "", "transmission", 0.1f, 6, 0.1f, 1, nullptr, 2},
                {"gear_2", "", "transmission", 0.1f, 6, 0.1f, 1, nullptr, 3},
                {"torque_split", "", "torque_controller", 0, 1, 0.1f, 1, &car::car_preset::torque_split_front}
            };
            fixture.nitrous_capacity = 1.0f;
            fixture.apply = [](const car::tuning_profile& profile, const car::car_preset&, const car::active_upgrades& selected,
                               car::car_preset& spec, car::tuning_effects& effects)
            {
                for (const auto& [key, value] : selected.settings)
                {
                    const auto* entry = profile.find_setting(key);
                    if (!entry || selected.stage(entry->part) < entry->min_stage) continue;
                    if (entry->field) spec.*(entry->field) = value;
                    else if (entry->gear >= 2 && entry->gear < spec.gear_count) spec.gear_ratios[entry->gear] = value;
                }
                if (selected.stage("suspension")) spec.front_spring_freq *= 1.05f;
                if (selected.stage("tires") == 1) spec.tire_wear_rate = 0.000001f;
                if (selected.stage("tires") == 2) spec.tire_wear_rate = 0.000002f;
                if (selected.stage("tires") == 3) effects.surface_grip[car::surface_dirt] = 2.0f;
                if (selected.stage("tires") == 4) effects.surface_grip[car::surface_ice] = 2.0f;
                if (selected.stage("supercharger"))
                {
                    spec.turbo_enabled = true;
                    spec.forced_induction = 1;
                    spec.boost_max_pressure = 0.5f;
                    spec.boost_min_rpm = spec.engine_idle_rpm;
                    spec.boost_wastegate_rpm = spec.engine_max_rpm;
                }
                if (selected.stage("nitrous")) effects.nitrous_flow = 0.03f;
                return true;
            };
            simulation.set_tuning_profile(fixture);
            if (!check(!simulation.set_upgrade_setting("spring_front", 2.0f), "Stock suspension accepted locked setting")) return false;
            if (!check(simulation.set_upgrade_stage("suspension", 1), "Racing suspension failed")) return false;
            simulation.set_upgrade_setting("spring_front", 1.2f);
            const float soft = simulation.get_multibody_state().corners[0].shock_stiffness;
            simulation.set_upgrade_setting("spring_front", 2.4f);
            const float stiff = simulation.get_multibody_state().corners[0].shock_stiffness;
            if (!check(soft > 0 && stiff > soft * 3.8f && stiff < soft * 4.2f, "Spring setting did not change physical coilover stiffness")) return false;
            const float damper_before = simulation.compute_damper_force(-0.1f, 1000.0f);
            simulation.set_upgrade_setting("bump", 1.8f);
            if (!check(fabsf(simulation.compute_damper_force(-0.1f, 1000.0f) - damper_before) > 1.0f, "Bump adjustment did not affect damper force")) return false;
            simulation.set_upgrade_setting("ride_front", 0.03f);
            simulation.set_upgrade_setting("camber_front", -0.05f);
            if (!check(fabsf(simulation.get_spec().ride_offset_front - 0.03f) < 0.0001f &&
                fabsf(simulation.get_spec().front_camber + 0.05f) < 0.0001f, "Alignment/ride settings not applied")) return false;
            simulation.set_upgrade_stage("lsd", 1);
            simulation.set_upgrade_setting("lsd_accel", 0.8f);
            simulation.set_upgrade_setting("lsd_decel", 0.1f);
            if (!check(simulation.get_spec().lsd_lock_ratio_accel == 0.8f && simulation.get_spec().lsd_lock_ratio_decel == 0.1f, "LSD settings not applied")) return false;
            simulation.set_upgrade_stage("transmission", 1);
            const float old_gear = simulation.get_spec().gear_ratios[2];
            if (!check(simulation.set_upgrade_setting("gear_1", old_gear + 0.1f) &&
                simulation.get_spec().gear_ratios[2] > old_gear, "Individual gearing not applied")) return false;
            if (!check(!simulation.set_upgrade_setting("gear_2", 6.0f) &&
                !simulation.set_upgrade_setting("spring_front", std::numeric_limits<float>::quiet_NaN()), "Invalid tuning accepted")) return false;
            const auto preview = simulation.preview_upgrade_stage("tires", 2);
            if (!check(simulation.get_upgrade_stage("tires") == 0 && simulation.set_upgrade_stage("tires", 2) &&
                simulation.get_spec().tire_wear_rate == preview.tire_wear_rate, "Tuning preview changed the car or disagreed with fit")) return false;
            const float slick_dirt = simulation.get_surface_friction(car::surface_dirt) * simulation.get_spec().tire_friction;
            const float slick_ice = simulation.get_surface_friction(car::surface_ice) * simulation.get_spec().tire_friction;
            const float slick_wear = simulation.get_spec().tire_wear_rate;
            simulation.set_upgrade_stage("tires", 3);
            if (!check(simulation.get_surface_friction(car::surface_dirt) * simulation.get_spec().tire_friction > slick_dirt, "Dirt tires provide no loose-surface advantage")) return false;
            simulation.set_upgrade_stage("tires", 4);
            if (!check(simulation.get_surface_friction(car::surface_ice) * simulation.get_spec().tire_friction > slick_ice, "Snow tires provide no ice advantage")) return false;
            simulation.set_upgrade_stage("tires", 1);
            if (!check(simulation.get_spec().tire_wear_rate < slick_wear, "Hard racing tire does not last longer")) return false;
            simulation.set_upgrade_stage("supercharger", 1);
            const float charged = simulation.get_boost_target(1.0f, 3000.0f);
            simulation.set_upgrade_stage("supercharger", 0);
            if (!check(charged > 0.3f && simulation.get_boost_target(1.0f, 3000.0f) == 0.0f, "Supercharger fitting/removal left incorrect boost")) return false;
            simulation.reset_upgrades();
            for (int i = 0; i < 20000; ++i) simulation.update_vehicle_condition(0.001f);
            if (!check(simulation.get_condition().oil_quality < 0.99999f, "Oil ageing lost to timestep rounding")) return false;
            simulation.service_vehicle("oil");
            simulation.get_body()->setLinearVelocity(physx::PxVec3(0, 0, 30));
            for (int i = 0; i < 40000; ++i) simulation.update_vehicle_condition(0.001f);
            if (!check(simulation.get_condition().chassis_quality < 1.0f, "Chassis fatigue lost to timestep rounding")) return false;
            simulation.get_body()->setLinearVelocity(physx::PxVec3(0));
            simulation.service_vehicle("oil");
            simulation.set_upgrade_stage("nitrous", 1);
            simulation.service_vehicle("nitrous_refill");
            simulation.mount_dyno(true);
            simulation.dyno.start_rpm = 4500;
            simulation.dyno.end_rpm = 5000;
            simulation.dyno.sweep = false;
            simulation.dyno.sweep_seconds = 120;
            simulation.dyno.throttle = 1;
            auto run = [&](bool inject)
            {
                simulation.dyno.running = false; // No CSV export from this in-memory regression.
                if (!simulation.start_dyno()) return -1.0f;
                simulation.set_nitrous(inject);
                for (int i = 0; i < 250; ++i) simulation.tick_dyno(0.01f);
                simulation.dyno.running = false;
                return simulation.dyno.samples.empty() ? -1.0f : simulation.dyno.samples.back().engine_net_nm;
            };
            const float fresh = run(false);
            auto condition = simulation.get_condition();
            condition.oil_quality = 0;
            simulation.set_condition(condition);
            const float old = run(false);
            if (!check(fresh > 0 && old < fresh - 5, "Old oil has no measured shaft-torque penalty")) return false;
            simulation.service_vehicle("oil");
            const float restored = run(false);
            if (!check(restored > old + 5, "Oil service failed to restore shaft torque")) return false;
            condition = simulation.get_condition();
            condition.engine_quality = 0;
            simulation.set_condition(condition);
            const float worn = run(false);
            if (!check(worn < restored * 0.95f && worn > restored * 0.8f, "A worn engine does not lose a believable share of its torque")) return false;
            simulation.service_vehicle("engine");
            if (!check(run(false) > worn + 5 && simulation.get_condition().engine_quality == 1.0f, "Engine rebuild failed to restore shaft torque")) return false;
            const float gas_before = simulation.get_condition().nitrous_kg;
            const float injected = run(true);
            if (!check(injected > restored + 20 && simulation.get_condition().nitrous_kg < gas_before, "Nitrous must increase measured torque and consume gas")) return false;
            condition = simulation.get_condition();
            condition.nitrous_kg = 0;
            condition.chassis_quality = 0.3f;
            simulation.set_condition(condition);
            const float empty = run(true);
            if (!check(empty < injected - 20 && simulation.get_nitrous_delivery() == 0, "Empty bottle still adds torque")) return false;
            simulation.mount_dyno(false); // The stand disables actor simulation; force tests need active bodies.
            simulation.update_multibody(0.01f);
            const float tired_force = simulation.get_multibody_state().corners[0].forces.elastic;
            simulation.service_vehicle("chassis");
            simulation.update_multibody(0.01f);
            const float restored_force = simulation.get_multibody_state().corners[0].forces.elastic;
            if (!check(tired_force > 0 && restored_force > tired_force, "Chassis restoration does not change actual suspension forces")) return false;
            SP_LOG_INFO("Tuning regression: spring %.0f -> %.0f N/m; crank fresh %.1f, old oil %.1f, serviced %.1f, nitrous %.1f, empty %.1f Nm",
                soft, stiff, fresh, old, restored, injected, empty);
            if (!check(simulation.get_condition().chassis_quality == 1.0f, "Chassis restoration failed")) return false;
            simulation.dyno.running = false;
            simulation.mount_dyno(false);
            if (!check(simulation.set_upgrade_stage("suspension", 1) && simulation.set_upgrade_setting("spring_front", 2.0f),
                "Could not set garage override")) return false;
            condition = simulation.get_condition();
            condition.engine_quality = 0.5f;
            simulation.set_condition(condition);
            simulation.set_tire_wear(0.25f);
            const auto saved_settings = simulation.get_upgrades().settings;
            const float saved_spring = simulation.get_spec().front_spring_freq;
            const auto save = std::filesystem::temp_directory_path() / "spartan_tuning_regression.xml";
            const bool saved = simulation.save_tuning(save.string());
            const auto saved_condition = simulation.get_condition();
            const bool loaded = simulation.reset_upgrades() && simulation.load_tuning(save.string());
            std::error_code remove_error;
            std::filesystem::remove(save, remove_error);
            std::filesystem::remove(save.string() + ".tmp", remove_error);
            if (!check(saved && loaded && simulation.get_upgrade_stage("nitrous") == 1 &&
                simulation.get_condition().engine_quality == 0.5f && std::abs(simulation.get_tire_wear() - 0.25f) < 0.001f &&
                simulation.get_condition().oil_quality == saved_condition.oil_quality, "Garage save/load did not preserve parts and condition")) return false;
            if (!check(simulation.get_upgrades().settings == saved_settings && simulation.get_spec().front_spring_freq == saved_spring,
                "Garage save/load changed manual overrides or reapplied a modifier")) return false;
            car::Simulation awd;
            auto preset = definition->performance;
            preset.drivetrain_type = 2;
            awd.load_car(preset);
            awd.set_tuning_profile(fixture);
            awd.set_upgrade_stage("torque_controller", 1);
            awd.set_upgrade_setting("torque_split", 0.7f);
            if (!check(awd.get_spec().torque_split_front == 0.7f, "AWD torque split setting not applied")) return false;
            fixture.apply = [](const car::tuning_profile&, const car::car_preset&, const car::active_upgrades&,
                               car::car_preset&, car::tuning_effects&) { return false; };
            awd.set_tuning_profile(fixture);
            if (!check(!awd.reset_upgrades() && awd.get_spec().torque_split_front == 0.7f, "Rejected reset changed the car or reported success")) return false;
            return true;
        });
        RunTest("World.ComponentCopy", Test_ComponentCopy);
        RunTest("RHI.BackendInitialization",  Test_RHI_BackendInitialization);
        RunTest("RHI.MemoryAllocation",          Test_RHI_MemoryAllocation);
        RunTest("Shader.CompilationPipeline",   Test_Shader_CompilationPipeline);
        RunTest("Renderer.PipelineStates",       Test_Renderer_PipelineStates);
        RunTest("RHI.CommandListRecording",   Test_RHI_CommandListRecording);
        RunTest("RHI.ResourceTransitions",      Test_RHI_ResourceTransitions);
        RunTest("Threading.ResourceCreation",  Test_Threading_ResourceCreation);

        m_delayed_tests_pending = true;
    }

    void SmokeTest::RunDelayedTests()
    {
        double elapsed_ms = Timer::GetTimeMs() - m_start_time_ms;
        std::ofstream file("logs/ci_test.txt");
        if (file.is_open())
        {
            if (m_all_tests_passed)
            {
                file << "0";
                SP_LOG_INFO("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
                SP_LOG_INFO("Smoke Tests: %d/%d PASSED in %.2f ms", m_passed_count, m_test_count, elapsed_ms);
                SP_LOG_INFO("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
            }
            else
            {
                file << "1" << std::endl;
                file << failures;
                SP_LOG_ERROR("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
                SP_LOG_ERROR("Smoke Tests: %d/%d FAILED in %.2f ms", m_passed_count, m_test_count, elapsed_ms);
                SP_LOG_ERROR("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
            }
            file.close();
        }
        if (Engine::HasArgument("--ci-exit")) Window::Close();
    }

    bool SmokeTest::Test_EnvironmentWeather(std::string& out_error)
    {
        const auto before = Environment::GetSettings();
        pugi::xml_document legacy;
        legacy.load_string("<World><Entities><Entity><light light_type='0' rain='0.6' cloud_coverage='0.3'/></Entity></Entities></World>");
        auto world = legacy.child("World");
        Environment::Load(world);
        bool valid = std::abs(Environment::GetRain() - 0.6f) < 0.001f;
        auto environment = world.append_child("Environment");
        environment.append_attribute("rain") = 0.2f;
        environment.append_attribute("cloud_coverage") = 0.1f;
        Environment::Load(world);
        valid &= std::abs(Environment::GetRain() - 0.2f) < 0.001f;
        pugi::xml_document saved;
        auto saved_world = saved.append_child("World");
        auto saved_environment = saved_world.append_child("Environment");
        Environment::Save(saved_environment);
        Environment::SetRain(0.0f);
        Environment::Load(saved_world);
        valid &= std::abs(Environment::GetRain() - 0.2f) < 0.001f;
        Environment::SetSettings(before);
        if (!valid) out_error = "Environment migration, explicit override or roundtrip failed";
        return valid;
    }

    bool SmokeTest::Test_ComponentCopy(std::string& out_error)
    {
        Entity* source = World::CreateEntity();
        Camera* camera = source->AddComponent<Camera>();
        auto settings = camera->GetSettings();
        settings.fov_horizontal_rad = 0.9f;
        settings.near_plane = 0.5f;
        settings.exposure_mode = CameraExposureMode::manual;
        settings.mouse_sensitivity = 0.7f;
        camera->ApplySettings(settings);
        Entity* clone = source->Clone();
        const auto copy = clone->GetComponent<Camera>()->GetSettings();
        bool valid = std::abs(copy.fov_horizontal_rad - settings.fov_horizontal_rad) < 0.001f &&
            copy.near_plane == settings.near_plane && copy.exposure_mode == settings.exposure_mode &&
            copy.mouse_sensitivity == settings.mouse_sensitivity;
        World::RemoveEntity(source);
        World::RemoveEntity(clone);
        if (!valid) out_error = "Camera clone lost authored settings";
        return valid;
    }

    bool SmokeTest::Test_PlayRestore(std::string& out_error)
    {
        Entity* child = World::GetEntityById(child_id);
        Entity* parent = World::GetEntityById(parent_id);
        Entity* deleted = World::GetEntityById(deleted_id);
        Light* light = child ? child->GetComponent<Light>() : nullptr;
        const bool valid = child && parent && deleted && light && child->GetParent() == parent && child->IsActive() &&
            child->GetPositionLocal() == math::Vector3(1, 2, 3) && light->GetIntensityPhotometric() == 1180.0f &&
            !World::GetEntityById(spawned_id) && !Engine::IsFlagSet(EngineMode::Playing);
        if (!valid) out_error = "Play stop failed to restore authored entities, hierarchy, active state or component settings";
        return valid;
    }

    bool SmokeTest::Test_RHI_BackendInitialization(std::string& out_error)
    {
        if (!RHI_Device::GetPrimaryPhysicalDevice())
        {
            out_error = "No physical device detected";
            return false;
        }

        if (RHI_Device::MemoryGetAllocatedMb() == 0 && RHI_Device::MemoryGetAvailableMb() > 0)
        {
            out_error = "Device reports zero allocated memory after init";
            return false;
        }

        if (!RHI_Device::GetQueue(RHI_Queue_Type::Graphics))
        {
            out_error = "Graphics queue not initialized";
            return false;
        }

        if (!Engine::IsHeadless())
        {
            RHI_SwapChain* swap_chain = RHI_Device::GetSwapChain();
            if (!swap_chain)
            {
                out_error = "Swap chain not initialized";
                return false;
            }
        }

        return true;
    }

    bool SmokeTest::Test_RHI_MemoryAllocation(std::string& out_error)
    {
        const uint32_t vertex_count = 3;
        const uint32_t vertex_size = sizeof(float) * 3;
        
        auto vertex_buffer = std::make_unique<RHI_Buffer>(
            RHI_Buffer_Type::Vertex,
            vertex_size,
            vertex_count,
            nullptr,
            false,
            "smoke_test_vb"
        );

        if (!vertex_buffer->GetRhiResource())
        {
            out_error = "Failed to allocate vertex buffer";
            return false;
        }

        // Check memory tracking
        uint64_t allocated_mb = RHI_Device::MemoryGetAllocatedMb();
        if (allocated_mb == 0)
        {
            out_error = "Memory tracking not functioning (reports 0 MB)";
            return false;
        }

        return true;
    }

    bool SmokeTest::Test_Shader_CompilationPipeline(std::string& out_error)
    {
        const std::string minimal_vs = R"(
            struct VS_INPUT { float3 pos : POSITION; };
            struct VS_OUTPUT { float4 pos : SV_POSITION; };

            VS_OUTPUT main_vs(VS_INPUT input) {
                VS_OUTPUT output;
                output.pos = float4(input.pos, 1.0);
                return output;
            }
        )";

        std::string test_vs_path = "smoke_test_minimal.vs.hlsl";
        
        {
            std::ofstream shader_file(test_vs_path);
            if (!shader_file.is_open())
            {
                out_error = "Failed to create temporary shader file";
                return false;
            }
            shader_file << minimal_vs;
            shader_file.close();
        }

        auto shader = std::make_unique<RHI_Shader>();
        shader->Compile(RHI_Shader_Type::Vertex, test_vs_path, true, RHI_Vertex_Type::Pos);
        RHI_Compiler::Shaders().Flush();
        
        // Cleanup file
        FileSystem::Delete(test_vs_path);

        if (!shader->IsCompiled())
        {
            out_error = "Shader compilation failed";
            return false;
        }

        // Hold the queue to exercise a deterministic pending pipeline and a skipped draw.
        std::promise<void> release;
        auto gate = release.get_future().share();
        auto& pipelines = RHI_Compiler::Pipelines();
        for (uint32_t i = 0; i < pipelines.GetWorkerCount(); ++i)
            pipelines.Submit([gate] { gate.wait(); });
        auto target = std::make_unique<RHI_Texture>(
            RHI_Texture_Type::Type2D, 16, 16, 1, 1, RHI_Format::D32_Float,
            RHI_Texture_Srv | RHI_Texture_Rtv, "smoke_async_depth");
        RHI_PipelineState pso;
        pso.name = "smoke_async_pipeline";
        pso.use_standard_resources = false;
        pso.shaders[RHI_Shader_Type::Vertex] = shader.get();
        pso.SetDepthTarget(target.get());
        pso.Prepare();
        RHI_Pipeline* pipeline = nullptr;
        RHI_Device::GetOrCreatePipeline(pso, pipeline);
        const uint32_t count = RHI_Device::GetPipelineCount();
        RHI_Device::GetOrCreatePipeline(pso, pipeline);
        const bool pending = !pipeline && count == RHI_Device::GetPipelineCount();
        if (RHI_CommandList* cmd = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics))
        {
            RHI_CommandList::SetPassName("smoke_async_pipeline");
            RHI_CommandList::SetUseStandardResources(false);
            RHI_CommandList::SetShader(shader.get());
            RHI_CommandList::SetDepthTarget(target.get());
            RHI_CommandList::Draw(3);
            RHI_CommandList::ImmediateExecutionEnd(cmd);
        }
        // Compilation must own its inputs even when the caller releases them.
        shader.reset();
        target.reset();
        release.set_value();
        RHI_Compiler::Pipelines().Flush();
        RHI_Device::GetOrCreatePipeline(pso, pipeline);
        if (!pending || !pipeline || !pipeline->GetRhiResource())
        {
            out_error = "Async pipeline did not transition from a deduplicated pending entry to ready";
            return false;
        }

        return true;
    }

    bool SmokeTest::Test_RHI_CommandListRecording(std::string& out_error)
    {
        auto texture = std::make_unique<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            64, 64, 1, 1,
            RHI_Format::R8G8B8A8_Unorm,
            RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit,
            "smoke_test_cmd_texture"
        );

        if (RHI_CommandList* cmd = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics))
        {
            RHI_CommandList::ClearTexture(texture.get(), Color(1, 0, 0, 1));

            RHI_CommandList::ImmediateExecutionEnd(cmd);
        }
        else
        {
            out_error = "Failed to begin immediate command list";
            return false;
        }

        return true;
    }

    bool SmokeTest::Test_RHI_ResourceTransitions(std::string& out_error)
    {
        auto texture = std::make_unique<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            64, 64, 1, 1,
            RHI_Format::R8G8B8A8_Unorm,
            RHI_Texture_Srv | RHI_Texture_Uav | RHI_Texture_Rtv | RHI_Texture_ClearBlit,
            "smoke_test_barrier"
        );

        if (RHI_CommandList* cmd = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics))
        {
            RHI_CommandList::ClearTexture(texture.get(), Color(1, 0, 0, 1));
            RHI_CommandList::ClearTexture(texture.get(), Color(0, 1, 0, 1));
            RHI_CommandList::ImmediateExecutionEnd(cmd);
        }
        else
        {
            out_error = "Failed to begin command list";
            return false;
        }

        return true;
    }

    bool SmokeTest::Test_Threading_ResourceCreation(std::string& out_error)
    {
        const uint32_t thread_count = 4;
        const uint32_t resources_per_thread = 10;
        
        std::vector<std::thread> threads;
        std::atomic<uint32_t> success_count{0};
        std::atomic<uint32_t> failure_count{0};
        
        for (uint32_t t = 0; t < thread_count; ++t)
        {
            threads.emplace_back([&, t]()
            {
                for (uint32_t i = 0; i < resources_per_thread; ++i)
                {
                    std::string name = "smoke_mt_buffer_" + std::to_string(t) + "_" + std::to_string(i);
                    
                    auto buffer = std::make_unique<RHI_Buffer>(
                        RHI_Buffer_Type::Vertex,
                        sizeof(float) * 3,
                        100,
                        nullptr,
                        false,
                        name.c_str()
                    );
                    
                    if (buffer && buffer->GetRhiResource())
                    {
                        success_count++;
                    }
                    else
                    {
                        failure_count++;
                    }
                }
            });
        }
        
        for (auto& thread : threads)
            thread.join();
        
        if (failure_count > 0)
        {
            out_error = "Multi-threaded resource creation failed: " + 
                        std::to_string(failure_count.load()) + " failures";
            return false;
        }
        
        return true;
    }

    bool SmokeTest::Test_Renderer_PipelineStates(std::string& out_error)
    {
        if (rhi_rasterizer_desc(RHI_RasterizerMode::Wireframe).polygon_mode != RHI_PolygonMode::Wireframe ||
            rhi_rasterizer_desc(RHI_RasterizerMode::SolidNoDepthClip).depth_clip != false)
        {
            out_error = "Invalid RHI rasterizer mode descriptor";
            return false;
        }

        if (!rhi_depth_desc(RHI_DepthMode::ReadWrite).write_enabled ||
            rhi_depth_desc(RHI_DepthMode::Off).test_enabled)
        {
            out_error = "Invalid RHI depth mode descriptor";
            return false;
        }

        if (rhi_blend_desc(RHI_BlendMode::Off).enabled ||
            !rhi_blend_desc(RHI_BlendMode::Alpha).enabled ||
            !rhi_blend_desc(RHI_BlendMode::Ui).enabled)
        {
            out_error = "Invalid RHI blend mode descriptor";
            return false;
        }

        return true;
    }

    Entity* SmokeTest::CreateTestCamera(const char* name, const math::Vector3& position)
    {
        Entity* entity = World::CreateEntity();
        entity->SetObjectName(name);
        Camera* camera = entity->AddComponent<Camera>();
        camera->SetExposureMode(CameraExposureMode::manual);
        entity->SetPositionLocal(position);
        return entity;
    }

    Entity* SmokeTest::CreateTestLight(const char* name, const math::Vector3& position, float intensity)
    {
        Entity* entity = World::CreateEntity();
        entity->SetObjectName(name);
        Light* light = entity->AddComponent<Light>();
        light->SetLightType(LightType::Directional);
        entity->SetPositionLocal(position);
        light->SetIntensity(intensity);
        return entity;
    }

    Entity* SmokeTest::CreateTestCube(const char* name, const math::Vector3& position)
    {
        Entity* entity = World::CreateEntity();
        entity->SetObjectName(name);
        Render* render = entity->AddComponent<Render>();
        render->SetMesh(MeshType::Cube);
        render->SetMaterial(Renderer::GetStandardMaterial());
        entity->SetPositionLocal(position);
        return entity;
    }

    std::unique_ptr<RHI_Buffer> SmokeTest::CreateStagingBuffer(RHI_Texture* texture, std::string& out_error)
    {
        if (!texture)
        {
            out_error = "Null texture provided";
            return nullptr;
        }

        const uint64_t data_size = texture->GetObjectSize(); // includes every mip copied by the RHI

        std::unique_ptr<RHI_Buffer> staging = std::make_unique<RHI_Buffer>(
            RHI_Buffer_Type::Readback,
            data_size,
            1,
            nullptr,
            true,
            "screenshot_staging"
        );

        if (!staging)
        {
            out_error = "Failed to create staging buffer";
            return nullptr;
        }

        return staging;
    }

    bool SmokeTest::CopyTextureToBuffer(RHI_Texture* texture, RHI_Buffer* buffer, std::string& out_error)
    {
        if (!texture || !buffer)
        {
            out_error = "Null texture or buffer provided";
            return false;
        }

        if (RHI_CommandList* cmd_list = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics))
        {
            RHI_CommandList::CopyTextureToBuffer(texture, buffer);
            RHI_CommandList::ImmediateExecutionEnd(cmd_list);
            return true;
        }

        out_error = "Failed to begin immediate command list";
        return false;
    }

    bool SmokeTest::ValidateCenterPixel(void* data, uint32_t width, uint32_t height, uint32_t bits_per_channel, uint32_t channel_count)
    {
        // frame_output is RGBA16F. Validate finite RGB, never alpha or raw float bytes.
        if (!data || !width || !height || bits_per_channel != 16 || channel_count != 4) return false;
        const auto half_to_float = [](uint16_t value)
        {
            const int exponent = (value >> 10) & 31, mantissa = value & 1023;
            if (exponent == 31) return std::numeric_limits<float>::quiet_NaN();
            const float magnitude = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24)
                : std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
            return (value & 0x8000) ? -magnitude : magnitude;
        };
        const uint16_t* pixel = static_cast<const uint16_t*>(data) + (static_cast<size_t>(height / 2) * width + width / 2) * 4;
        float rgb[] = { half_to_float(pixel[0]), half_to_float(pixel[1]), half_to_float(pixel[2]) };
        if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]))
            return false;

        // A green Rec.709 emitter has nonzero red and blue in PQ Rec.2020.
        // Compare the channel ratios in the original linear primaries.
        const RHI_SwapChain* swapchain = RHI_Device::GetSwapChain();
        const bool hdr = swapchain && swapchain->IsHdr();
        const bool pq = hdr && swapchain->GetFormat() == RHI_Format::R10G10B10A2_Unorm;
        ImageImporter::DecodeToLinearRec709(rgb, pq ? ImageColorSpace::Hdr10 : (hdr ? ImageColorSpace::LinearRec709 : ImageColorSpace::Srgb));
        SP_LOG_INFO("Render fixture linear Rec.709: %.5f, %.5f, %.5f", rgb[0], rgb[1], rgb[2]);
        return rgb[1] > std::max(rgb[0], rgb[2]) * 1.5f + 0.01f;
    }

    bool SmokeTest::Test_Render_BasicCube(std::string& out_error)
    {
        if (!render_test_ready)
        {
            out_error = "Timed out waiting for the render fixture";
            return false;
        }
        RHI_Texture* output = Renderer::GetRenderTarget(Renderer_RenderTarget::frame_output);
        auto staging = CreateStagingBuffer(output, out_error);
        if (!staging || !CopyTextureToBuffer(output, staging.get(), out_error)) return false;
        const bool valid = ValidateCenterPixel(staging->GetMappedData(), output->GetWidth(), output->GetHeight(),
            output->GetBitsPerChannel(), output->GetChannelCount());
        if (!valid) out_error = "Expected finite green RGB from the emissive cube after rendering";
        return valid;
    }
}
