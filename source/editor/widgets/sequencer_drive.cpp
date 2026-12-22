/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "sequencer.h"
#include "drive_take.h"
#include "world/environment/weather.h"
#include "world/components/animator.h"
#include "world/components/camera.h"
#include "world/components/physics.h"
#include "world/world.h"
#include "car/car.h"
#include "car/car_presets.h"
#include "input/input.h"
#include "rendering/renderer.h"
#include "file_system/file_system.h"
#include <filesystem>

using namespace spartan;
using namespace spartan::math;
using namespace std;

namespace
{
    Car* occupied_car()
    {
        for (Car* car : Car::GetAll())
            if (car && car->IsOccupied() && car->GetRootEntity() && car->GetDefinition()) return car;
        return nullptr;
    }

    string drive_world()
    {
        return FileSystem::GetFileNameFromFilePath(World::GetFilePath());
    }

    // Capture the final post-IK local transforms, including hands and gear changes.
    // No driver logic or drivetrain inputs are rerun during review.
    void drive_pose(Car* car, uint64_t driver_id, drive_take::Frame& frame, bool apply)
    {
        vehicle_pose(frame.car, car, apply);
        auto local_pose = [apply](Entity* part, race_take::Pose& pose)
        {
            if (!part) return;
            if (apply)
            {
                part->SetPositionLocal(pose.position);
                part->SetRotationLocal(pose.rotation);
            }
            else pose = {part->GetPositionLocal(), part->GetRotationLocal()};
        };
        if (car->GetBodyEntity() != car->GetRootEntity()) local_pose(car->GetBodyEntity(), frame.body);
        if (car->GetSteeringWheelId()) local_pose(World::GetEntityById(car->GetSteeringWheelId()), frame.steering);

        Entity* driver = driver_id ? World::GetEntityById(driver_id) : nullptr;
        if (!driver) return;
        Animator* animator = driver->GetComponent<Animator>();
        if (apply)
        {
            driver->SetPositionAndRotation(frame.driver.position, frame.driver.rotation);
            if (!animator || frame.joints.empty() || animator->GetCurrentLocalPose().size() != frame.joints.size()) return;
            vector<Matrix> locals;
            locals.reserve(frame.joints.size());
            for (const auto& joint : frame.joints)
                locals.emplace_back(joint.pose.position, joint.pose.rotation, joint.scale);
            animator->SetExternalPose(locals);
        }
        else
        {
            frame.driver = {driver->GetPosition(), driver->GetRotation()};
            if (!animator || animator->GetCurrentLocalPose().size() > 512) return;
            frame.joints.reserve(animator->GetCurrentLocalPose().size());
            for (const auto& local : animator->GetCurrentLocalPose())
            {
                auto& joint = frame.joints.emplace_back();
                local.Decompose(joint.scale, joint.pose.rotation, joint.pose.position);
            }
        }
    }

    bool drive_name_valid(const string& name)
    {
        return !name.empty() && name.size() <= 64 &&
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == string::npos;
    }
}

Sequencer::DriveStatus Sequencer::GetDriveStatus() const
{
    const auto& d = *m_drive;
    DriveStatus status;
    status.recording = d.recording;
    status.reviewing = d.reviewing;
    status.car = d.player;
    status.duration = d.take.Duration();
    status.samples = d.take.frames.size();
    status.actors = d.take.actors.Count();
    status.missing = d.take.actors.Missing();
    status.offset = d.offset;
    status.rate = d.rate;
    for (const auto& moment : d.take.moments)
        ++(moment.splash ? status.splashes : status.impacts);
    return status;
}

string Sequencer::DriveCommand(const string& action, const string& name, optional<float> offset, optional<float> rate)
{
    using drive_take::Session;
    auto& d = *m_drive;
    if (action == "status") return {};
    if (action == "stop")
    {
        if (!d.recording) return "No drive is recording.";
        d.recording = false;
        d.notice_until = Timer::GetTimeSec() + 3;
        d.message = d.take.frames.size() >= 2 ? "Stopped. Review or save your drive." : "Drive too short to review.";
        SP_LOG_INFO("Drive stopped at %.2f seconds.", d.take.Duration());
        return {};
    }
    if (action == "live")
    {
        LeaveDrive();
        return {};
    }
    if (m_render_status.active || m_cutscene || m_race.armed || m_race.recording || m_race.replay)
        return "Finish the render, cutscene or race take first.";
    if (d.recording) return "Stop the current recording first.";
    if (action == "save" || action == "load")
    {
        if (!drive_name_valid(name)) return "Use 1 to 64 letters, digits, underscores or hyphens.";
        const string base = Session::directory + name;
        const string path = base + ".take";
        if (action == "save")
        {
            if (d.take.frames.size() < 2) return "Record a drive first.";
            error_code error;
            filesystem::create_directories(Session::directory, error);
            if (error) return "Cannot create the drive folder.";
            if (filesystem::exists(path, error) || filesystem::exists(base + ".xml", error))
                return "That name is already used. Choose another.";
            const string temp = path + ".part";
            if (filesystem::exists(temp, error)) return "A partial save exists. Choose another name.";
            if (d.take.Save(temp)) filesystem::rename(temp, path, error);
            else error = make_error_code(errc::io_error);
            if (error)
            {
                filesystem::remove(temp, error);
                return "Could not save the drive. Check the data and free space.";
            }
            if (!d.reviewing && !d.edits.empty())
            {
                ofstream timeline(base + ".xml", ios::binary);
                timeline << d.edits;
                timeline.close();
                if (!timeline) return "Drive saved, but the camera edit could not be written.";
            }
            d.name = name;
            if (d.reviewing)
            {
                m_file_path = d.Timeline();
                Save();
            }
            d.message = "Saved " + path;
        }
        else
        {
            if (d.reviewing) return "Return to live before loading a drive.";
            drive_take::Take take;
            if (!take.Load(path)) return "Missing, incomplete or invalid drive.";
            if (take.world != drive_world()) return "Open the world where the drive was recorded.";
            d = Session{};
            d.take = move(take);
            d.name = name;
            d.message = "Loaded " + name;
        }
        return {};
    }
    if (action == "record" || (action == "review" && !d.reviewing))
    {
        if (m_playing || d.reviewing || m_entered_play || m_preview || m_scrubbing)
            return "Stop playback and disable shot preview first.";
        if (!Engine::IsFlagSet(EngineMode::Playing) || World::IsPlayBooting()) return "Enter Play and get in a car first.";
        Car* car = occupied_car();
        if (!car) return "Get in a car first.";
        if (action == "record")
        {
            if (!Engine::IsPlayingUnpaused()) return "Resume driving before recording.";
            d = Session{};
            d.take.world = drive_world();
            d.take.model = car->GetDefinition()->file_path;
            d.player = car->GetRootEntity()->GetObjectId();
            d.driver = race_driver_id();
            d.recording = true;
            SP_LOG_INFO("Recording drive. Press F4 to stop.");
            return {};
        }
        if (d.take.frames.size() < 2) return "Record or load a drive first.";
        if (d.take.world != drive_world() || d.take.model != car->GetDefinition()->file_path)
            return "Review in the original world and car model: " + d.take.model;
        if ((offset && (!isfinite(*offset) || *offset < 0 || *offset > d.take.Duration())) ||
            (rate && (!isfinite(*rate) || *rate < .05f || *rate > 4))) return "Invalid source offset or speed.";

        d.player = car->GetRootEntity()->GetObjectId();
        d.driver = race_driver_id();
        d.paused = Engine::IsFlagSet(EngineMode::Paused);
        d.environment = Environment::GetSettings();
        d.previous_path = m_file_path;
        d.previous_duration = m_duration;
        d.previous_loop = m_loop;
        d.previous_time = m_time;
        Entity* active = World::GetActiveCameraOverride();
        d.previous_camera = active ? active->GetObjectId() : 0;
        d.focus = World::GetCameraFocusDistance();
        d.exposure = World::GetCameraExposureBias();
        d.live = {};
        d.live.wetness = Weather::GetWetness();
        d.live.pooled = Weather::GetRainPuddliness();
        drive_pose(car, d.driver, d.live, false);
        if (Entity* driver = World::GetEntityById(d.driver))
            if (auto* animator = driver->GetComponent<Animator>())
            {
                d.animated = animator->IsPlaying();
                d.external = animator->IsExternalPoseActive();
                d.foot_ik = animator->GetFootIkEnabled();
            }

        Engine::SetFlag(EngineMode::Paused, true);
        d.take.actors.Begin(car);
        d.reviewing = true;
        d.view = drive_take::View::Timeline;
        d.last = -1;
        d.message.clear();
        m_file_path = d.Timeline();
        m_duration = max(1.f, d.take.Duration());
        m_loop = false;
        Load();
        FitView();
        m_preview = true;
        m_last_event = -1;
        d.sample = d.take.Sample(d.offset, 0.f);
        DriveCamera(0.f);
        Renderer::NotifyCameraCut();
    }
    if (!d.reviewing || (action != "review" && action != "trim")) return "Review a drive first.";
    if (offset || rate)
    {
        if (offset && (!isfinite(*offset) || *offset < 0 || *offset > d.take.Duration())) return "Invalid source offset.";
        if (rate && (!isfinite(*rate) || *rate < .05f || *rate > 4)) return "Speed must be between 0.05 and 4.";
        const float current = d.offset + m_time * d.rate;
        if (offset) d.offset = *offset;
        if (rate) d.rate = *rate;
        m_duration = clamp((d.take.Duration() - d.offset) / d.rate, 1.f, 3600.f);
        m_time = offset ? 0.f : clamp((current - d.offset) / d.rate, 0.f, m_duration);
        d.last = -1;
        FitView();
        Save();
    }
    return {};
}

void Sequencer::RecordDrive(float dt)
{
    auto& d = *m_drive;
    Car* car = occupied_car();
    if (!Engine::IsFlagSet(EngineMode::Playing) || !car || car->GetRootEntity()->GetObjectId() != d.player || m_cutscene)
    {
        d.recording = false;
        d.message = "Recording stopped when the drive ended.";
        return;
    }
    if (!Engine::IsPlayingUnpaused() || !(dt > 0.f)) return;
    drive_take::Frame frame;
    frame.time = d.take.frames.empty() ? 0.f : min(3600.f, d.take.Duration() + dt);
    if (!d.take.frames.empty() && frame.time <= d.take.Duration()) return;
    drive_pose(car, d.driver, frame, false);
    if (auto* physics = car->GetRootEntity()->GetComponent<Physics>()) frame.car.velocity = physics->GetLinearVelocity();
    if (Camera* camera = World::GetCamera())
    {
        frame.camera = {camera->GetEntity()->GetPosition(), camera->GetEntity()->GetRotation()};
        frame.fov = camera->GetFovHorizontalDeg();
    }
    const auto settings = Environment::GetSettings();
    frame.day = static_cast<float>(floor(settings.utc_days));
    frame.fraction = static_cast<float>(settings.utc_days - frame.day);
    frame.rain = settings.rain;
    frame.clouds = settings.cloud_coverage;
    frame.puddles = settings.puddliness;
    frame.wetness = Weather::GetWetness();
    frame.pooled = Weather::GetRainPuddliness();
    frame.wind = settings.wind;
    CaptureCarReplayEffects(car, frame.effects);
    frame.audio = drive_audio::Capture(car);
    d.take.actors.Capture(car, frame.time);
    d.take.Append(move(frame));
    if (d.take.frames.size() >= race_take::Take::limit || d.take.Duration() >= 3600.f ||
        d.take.bytes >= drive_take::Take::budget || d.take.actors.Full())
    {
        d.recording = false;
        d.notice_until = Timer::GetTimeSec() + 4;
        d.message = d.take.actors.Full() ? "Reached the nearby actor recording limit." : "Reached the drive recording limit.";
        SP_LOG_WARNING("%s", d.message.c_str());
    }
}

void Sequencer::ReviewDrive(float dt)
{
    auto& d = *m_drive;
    Car* car = occupied_car();
    if (!Engine::IsFlagSet(EngineMode::Playing) || !car || car->GetRootEntity()->GetObjectId() != d.player)
    {
        LeaveDrive();
        return;
    }
    const float time = min(d.take.Duration(), d.offset + max(m_time, 0.f) * d.rate);
    const float step = time - d.last;
    const bool seek = d.last < 0 || step < 0 || step > (m_playing ? max(.1f, dt * d.rate * 2.f) : .0001f);
    const bool moving = m_playing && m_time >= 0.f && time < d.take.Duration();
    const float rate = moving ? d.rate : 0.f;
    if (seek)
    {
        ResetCarReplayEffects();
        ResetReplayLens();
        Renderer::NotifyCameraCut();
        m_last_event = -1;
    }
    d.sample = d.take.Sample(time, rate);
    auto& sample = d.sample;
    drive_pose(car, d.driver, sample, true);
    d.take.actors.Apply(time, rate, moving ? dt : 0.f);
    auto settings = d.environment;
    settings.utc_days = static_cast<double>(sample.day) + sample.fraction;
    settings.time_scale = 0;
    settings.rain = sample.rain;
    settings.cloud_coverage = sample.clouds;
    settings.puddliness = sample.puddles;
    settings.wind = sample.wind;
    Environment::SetSettings(settings);
    Weather::SetWetness(sample.wetness, sample.pooled);

    // Replay persistent strips through a seek. One-shot sounds are only fired
    // when crossing their timestamp during forward playback.
    auto audio = sample.audio;
    audio.impact = 0;
    const auto end = d.take.After(time);
    for (auto it = d.take.After(seek ? time - 60.f : d.last); it != end; ++it)
    {
        ReplayCarSkidMarks(car, it->effects, it->time);
        if (!seek) audio.impact = max(audio.impact, it->audio.impact);
    }
    SubmitCarReplayEffects(car, sample.effects, sample.car.velocity, time, seek ? 0.f : step);
    drive_audio::Apply(car, audio, moving && !m_render_status.active, seek);
    d.last = time;
}

void Sequencer::LeaveDrive()
{
    auto& d = *m_drive;
    if (!d.reviewing) return;
    if (m_render_status.active) StopRender();
    Save();
    d.reviewing = false;
    m_playing = false;
    RestoreTracks();
    UpdatePortraitLights(0.f);
    ResetCarReplayEffects();
    ResetReplayLens();
    d.take.actors.End();
    Car* car = FindCar(World::GetEntityById(d.player));
    if (car && car->GetRootEntity() && car->GetRootEntity()->GetObjectId() == d.player)
        drive_pose(car, d.driver, d.live, true);
    drive_audio::Restore(car);
    if (Entity* driver = World::GetEntityById(d.driver))
        if (auto* animator = driver->GetComponent<Animator>())
        {
            if (!d.external) animator->ClearExternalPose();
            if (d.animated) animator->Resume();
            animator->SetFootIkEnabled(d.foot_ik);
        }
    Environment::SetSettings(d.environment);
    Weather::SetWetness(d.live.wetness, d.live.pooled);
    m_file_path = d.previous_path;
    m_duration = d.previous_duration;
    m_loop = d.previous_loop;
    Load();
    m_time = min(m_duration, d.previous_time);
    FitView();
    World::SetActiveCamera(World::GetEntityById(d.previous_camera), d.focus, d.exposure);
    if (Entity* camera = World::GetEntityById(d.camera)) World::RemoveEntity(camera);
    d.camera = 0;
    Renderer::NotifyCameraCut();
    if (!d.paused) Engine::SetFlag(EngineMode::Paused, false);
}

void Sequencer::OnWorldUnloading()
{
    // Entities have already been released, so discard scene bindings without touching them.
    if (m_drive->reviewing)
    {
        ResetCarReplayEffects();
        drive_audio::Restore(nullptr);
        if (!m_drive->paused) Engine::SetFlag(EngineMode::Paused, false);
    }
    m_drive->take.actors.End();
    m_drive->camera = m_drive->player = m_drive->driver = 0;
    m_drive->recording = m_drive->reviewing = false;
}

void Sequencer::DriveCamera(float dt)
{
    auto& d = *m_drive;
    Entity* lens = World::GetEntityById(d.camera);
    if (!lens)
    {
        lens = World::CreateEntity();
        lens->SetTransient(true);
        lens->SetObjectName("drive_review_camera");
        auto* camera = lens->AddComponent<Camera>();
        if (auto* source = World::GetGameplayCamera()) camera->ApplySettings(source->GetSettings());
        camera->SetFlag(CameraFlags::CanBeControlled, false);
        camera->SetFlag(CameraFlags::PhysicalBodyAnimation, false);
        d.camera = lens->GetObjectId();
    }
    auto* camera = lens->GetComponent<Camera>();
    auto pose = d.sample.camera;
    float fov = d.sample.fov;
    if (d.view == drive_take::View::Chase)
    {
        const auto& root = d.sample.car.root;
        const Quaternion yaw = Quaternion::FromEulerAngles(0.f, root.rotation.Yaw(), 0.f);
        pose.position = root.position + yaw * Vector3(0.f, 1.8f, -6.f);
        pose.rotation = Quaternion::FromLookRotation((root.position - pose.position).Normalized(), Vector3::Up);
        fov = 65.f;
    }
    else if (d.view == drive_take::View::Free)
    {
        pose = {lens->GetPosition(), lens->GetRotation()};
        fov = camera->GetFovHorizontalDeg();
        if (!m_render_status.active && Input::GetMouseIsInViewport() && Input::GetKey(KeyCode::Click_Right))
        {
            const auto mouse = Input::GetMouseDelta();
            auto angles = pose.rotation.ToEulerAngles();
            pose.rotation = Quaternion::FromEulerAngles(clamp(angles.x + mouse.y * .12f, -89.f, 89.f), angles.y + mouse.x * .12f, 0.f);
            auto axis = [](KeyCode plus, KeyCode minus) { return float(Input::GetKey(plus)) - float(Input::GetKey(minus)); };
            const Vector3 motion(axis(KeyCode::D, KeyCode::A), axis(KeyCode::E, KeyCode::Q), axis(KeyCode::W, KeyCode::S));
            pose.position += pose.rotation * motion * (min(dt, .1f) * (Input::GetKey(KeyCode::Shift_Left) ? 25.f : 5.f));
            fov = clamp(fov - Input::GetMouseWheelDelta().y * 2.f, 10.f, 130.f);
        }
    }
    lens->SetPositionAndRotation(pose.position, pose.rotation);
    camera->SetFovHorizontalDeg(fov);
    World::SetActiveCamera(lens);
    camera->RefreshMatrices();
}

void Sequencer::DrawDriveMenu()
{
    auto& d = *m_drive;
    auto run = [&](const string& action, const string& name = {})
    {
        d.message.clear();
        const string error = DriveCommand(action, name);
        if (!error.empty()) d.message = error;
    };
    ImGui::Text("Drive    %.2f s    %zu actors", d.take.Duration(), d.take.actors.Count());
    if (d.recording)
    {
        if (ImGui::Button("Stop recording   F4")) run("stop");
    }
    else if (!d.reviewing)
    {
        if (ImGui::Button("Record drive   F4")) run("record");
        if (d.take.frames.size() >= 2)
        {
            ImGui::SameLine();
            if (ImGui::Button("Review drive")) run("review");
            if (d.name.empty()) ImGui::TextDisabled("Save before starting or loading another drive.");
        }
        if (ImGui::BeginMenu("Load drive"))
        {
            bool any = false;
            if (FileSystem::IsDirectory(d.directory))
                for (const auto& file : FileSystem::GetFilesInDirectory(d.directory))
                    if (FileSystem::GetExtensionFromFilePath(file) == ".take")
                    {
                        const string name = FileSystem::GetFileNameWithoutExtensionFromFilePath(file);
                        if (ImGui::MenuItem(name.c_str())) run("load", name);
                        any = true;
                    }
            if (!any) ImGui::TextDisabled("No saved drives yet.");
            ImGui::EndMenu();
        }
    }
    else
    {
        if (ImGui::Button("Return to driving")) run("live");
        if (!d.reviewing) return;
        if (d.take.actors.Missing()) ImGui::TextDisabled("%zu unavailable actors", d.take.actors.Missing());
        int view = static_cast<int>(d.view);
        if (ImGui::Combo("Camera", &view, "Timeline\0Recorded\0Chase\0Free\0"))
        {
            d.view = static_cast<drive_take::View>(view);
            if (d.view == drive_take::View::Free)
            {
                Camera* active = World::GetCamera();
                if (Entity* lens = World::GetEntityById(d.camera); lens && active)
                {
                    lens->SetPositionAndRotation(active->GetEntity()->GetPosition(), active->GetEntity()->GetRotation());
                    lens->GetComponent<Camera>()->SetFovHorizontalDeg(active->GetFovHorizontalDeg());
                }
            }
            m_last_event = -1;
            Renderer::NotifyCameraCut();
        }
        if (d.view == drive_take::View::Free)
            ImGui::TextDisabled("Hold RMB in viewport. WASD move, Q/E height,\nShift fast, mouse wheel zoom.");
        const bool fixed_shot = ImGui::Button("Fixed shot");
        ImGui::SameLine();
        const bool track = ImGui::Button("Track car");
        ImGui::SameLine();
        const bool follow = ImGui::Button("Follow car");
        if (fixed_shot || track || follow)
        {
            if (Camera* camera = World::GetCamera())
            {
                CameraEvent shot;
                shot.time = m_time;
                shot.rig = true;
                shot.position_start = shot.position_end = camera->GetEntity()->GetPosition();
                shot.look_start = shot.look_end = shot.position_start + camera->GetEntity()->GetForward() * 10.f;
                if (Entity* root = World::GetEntityById(d.player); root && !fixed_shot)
                {
                    shot.target_entity_id = GetPersistentEntity(root)->GetObjectId();
                    shot.look_start = shot.look_end = Vector3::Up * .8f;
                    if (follow)
                    {
                        shot.anchor_entity_id = shot.target_entity_id;
                        shot.space = ShotSpace::AnchorHeading;
                        const Quaternion yaw = Quaternion::FromEulerAngles(0.f, root->GetRotation().Yaw(), 0.f);
                        shot.position_start = shot.position_end = yaw.Inverse() * (shot.position_start - GetShotOrigin(root));
                    }
                }
                shot.fov_start = shot.fov_end = camera->GetFovHorizontalDeg();
                const int index = GetEventIndexAtTime(m_time);
                if (index >= 0 && m_events[index].time == m_time) UpdateCameraEvent(index, shot);
                else AddCameraEvent(shot);
                d.view = drive_take::View::Timeline;
                m_last_event = -1;
                m_selected = GetEventIndexAtTime(m_time);
            }
        }
        float offset = d.offset, rate = d.rate;
        if (ImGui::SliderFloat("Source in", &offset, 0.f, d.take.Duration(), "%.3f s"))
            d.message = DriveCommand("trim", {}, offset);
        if (ImGui::SliderFloat("Speed", &rate, .05f, 4.f, "%.2fx"))
            d.message = DriveCommand("trim", {}, {}, rate);
        if (!d.take.moments.empty() && ImGui::BeginMenu("Jump to moment"))
        {
            for (const auto& moment : d.take.moments)
            {
                const float time = (moment.time - d.offset) / d.rate;
                if (time < 0.f || time > m_duration) continue;
                char label[64];
                snprintf(label, sizeof(label), "%.3f s    %s", time, moment.splash ? "Splash" : "Impact");
                if (ImGui::MenuItem(label)) { m_time = time; m_playing = false; }
            }
            ImGui::EndMenu();
        }
    }
    if (!d.recording && d.take.frames.size() >= 2)
    {
        if (!d.name.empty()) ImGui::TextDisabled("Saved drive: %s", d.name.c_str());
        static char name[65] = "drive_01";
        ImGui::SetNextItemWidth(166.f);
        ImGui::InputText("##drive_name", name, sizeof(name));
        ImGui::SameLine();
        if (ImGui::Button("Save drive")) run("save", name);
    }
    if (!d.message.empty()) ImGui::TextWrapped("%s", d.message.c_str());
}
