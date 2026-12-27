/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "../commands/console/console_commands.h"
#include "../core/engine.h"
#include "../core/progress_tracker.h"
#include "../editor/selection.h"
#include "../rendering/renderer.h"
#include "../world/components/camera.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#ifdef _WIN32
#include "../video/video.h"
#endif
//===============================================

// the editor camera and what it captures, screenshots and video
namespace spartan::mcp_camera
{
    using namespace mcp_common;

    namespace
    {
        std::string normalize_screenshot_path(const std::optional<std::string>& path)
        {
            std::filesystem::path file_name =
                path && !path->empty()
                ? std::filesystem::path(*path).filename()
                : std::filesystem::path("mcp_screenshot_" + std::to_string(Renderer::GetFrameNumber()) + ".png");
            if (file_name.extension().empty())
            {
                file_name.replace_extension(".png");
            }
            return std::filesystem::absolute(
                std::filesystem::path(World::GetGeneratedResourceDirectory()) /
                "thumbnails" /
                file_name
            ).lexically_normal().generic_string();
        }

        bool is_screenshot_path_valid(const std::string& path)
        {
            const std::filesystem::path screenshot_root =
                std::filesystem::absolute(
                    std::filesystem::path(World::GetGeneratedResourceDirectory()) /
                    "thumbnails"
                ).lexically_normal();
            const std::filesystem::path file_path = std::filesystem::path(path).lexically_normal();
            const std::filesystem::path relative = file_path.lexically_relative(screenshot_root);
            if (relative.empty())
            {
                return false;
            }
            const auto first = relative.begin();
            return (first != relative.end() && (*first).generic_string() != "..");
        }

#ifdef _WIN32
        std::string command_video_recording(const McpRequest& request)
        {
            const std::string action = get_argument(request, "action").value_or("status");
            if (action == "start")
            {
                if (Video::IsRecording() || Video::IsSaving())
                    return json_error("A recording is already in progress or being saved.");
                // Local recording defaults to narration. Automation must never open the mic or listen to other apps.
                if (!Video::Start(Video::game_audio, false))
                    return json_error(Video::Error());
            }
            else if (action == "stop")
            {
                Video::Stop();
            }
            else if (action != "status")
                return json_error("Expected start, stop or status.");

            std::string json = "{\"ok\":true";
            json += ",\"recording\":" + json_bool(Video::IsRecording());
            json += ",\"paused\":" + json_bool(Video::IsRecordingPaused());
            json += ",\"markers\":" + std::to_string(Video::MarkerCount());
            json += ",\"saving\":" + json_bool(Video::IsSaving());
            json += ",\"elapsed\":" + std::to_string(Video::Elapsed());
            json += ",\"path\":" + json_string(Video::Path());
            json += ",\"error\":" + json_string(Video::Error());
            return json + "}";
        }
#endif

        std::string command_screenshot_take(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::string path = normalize_screenshot_path(get_argument(request, "path"));
            if (!is_screenshot_path_valid(path))
            {
                return json_error("screenshot path must be inside cache/mcp/blockout/thumbnails");
            }
            std::string extension = std::filesystem::path(path).extension().generic_string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const std::string source = get_argument(request, "source").value_or("scene");
            const bool radiance = source == "restir_diffuse" || source == "restir_specular";
            if (source != "scene" && !radiance)
                return json_error("unknown screenshot source");
            if (extension != (radiance ? ".exr" : ".png"))
                return json_error(radiance ? "radiance path must be an .exr file" : "screenshot path must be a .png file");
            // with no camera the renderer draws nothing to capture, so the request would never complete
            const std::optional<std::string> ui_value = ConsoleRegistry::Get().GetValueAsString("r.screenshot_ui");
            const bool ui_capture = ui_value && std::atof(ui_value->c_str()) > 0.0;
            if (!ui_capture && (World::GetCamera() == nullptr || World::GetCamera()->GetEntity() == nullptr))
            {
                return json_error("no camera to capture, load a world first");
            }

            std::filesystem::create_directories(std::filesystem::path(path).parent_path());

            const bool accepted = radiance
                ? Renderer::ScreenshotRestirRadiance(path, source == "restir_specular")
                : Renderer::Screenshot(path);
            if (!accepted)
            {
                return json_error("screenshot already pending or requested renderer unavailable");
            }

            std::string json = "{\"ok\":true";
            json += ",\"path\":" + json_string(path);
            json += ",\"ready\":false";
            json += ",\"async\":true";
            json += ",\"note\":" + json_string("screenshot will be written after the next rendered frame");
            json += "}";
            return json;
        }

        float fit_camera_distance_to_bounds(
            const math::BoundingBox& bounds,
            const math::Quaternion& rotation,
            const float fov_horizontal,
            const float fov_vertical,
            const float near_plane,
            const float padding
        )
        {
            const math::Vector3 center = bounds.GetCenter();
            const math::Vector3 forward = rotation * math::Vector3::Forward;
            const math::Vector3 right = rotation * math::Vector3::Right;
            const math::Vector3 up = rotation * math::Vector3::Up;
            const float tan_horizontal = std::tan(fov_horizontal * 0.5f);
            const float tan_vertical = std::tan(fov_vertical * 0.5f);
            float distance = near_plane * 2.0f;
            std::array<math::Vector3, 8> corners;
            bounds.GetCorners(&corners);
            for (const math::Vector3& corner : corners)
            {
                const math::Vector3 offset = corner - center;
                const float depth = math::Vector3::Dot(offset, forward);
                const float horizontal = std::abs(math::Vector3::Dot(offset, right));
                const float vertical = std::abs(math::Vector3::Dot(offset, up));
                distance = std::max(distance, horizontal * padding / tan_horizontal - depth);
                distance = std::max(distance, vertical * padding / tan_vertical - depth);
                distance = std::max(distance, near_plane * 2.0f - depth);
            }
            return distance;
        }

        std::string command_viewport_frame(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("viewport frame requires edit mode");
            }

            Camera* camera = World::GetCamera();
            if (camera == nullptr)
            {
                return json_error("camera not found");
            }

            Entity* target_entity = nullptr;
            if (get_argument(request, "id"))
            {
                std::string error;
                target_entity = get_entity_from_request(request, error);
                if (target_entity == nullptr)
                {
                    return json_error(error);
                }
                spartan::Selection::ClearSelection();
                spartan::Selection::AddToSelection(target_entity);
            }
            else
            {
                target_entity = spartan::Selection::GetSelectedEntity();
            }
            if (target_entity == nullptr)
            {
                return json_error("no entity selected to frame");
            }

            math::BoundingBox bounds;
            bool has_bounds = false;
            std::vector<Entity*> entities = { target_entity };
            target_entity->GetDescendants(&entities);
            for (Entity* entity : entities)
            {
                if (entity == nullptr)
                {
                    continue;
                }
                if (Render* render = entity->GetComponent<Render>())
                {
                    const math::BoundingBox& render_bounds = render->GetBoundingBox();
                    if (
                        !render_bounds.GetMin().IsFinite() ||
                        !render_bounds.GetMax().IsFinite() ||
                        render_bounds.GetSize().LengthSquared() <= 0.0f
                    )
                    {
                        continue;
                    }
                    if (!has_bounds)
                    {
                        bounds = render_bounds;
                        has_bounds = true;
                    }
                    else
                    {
                        bounds.Merge(render_bounds);
                    }
                }
            }

            const math::Vector3 target = has_bounds
                ? bounds.GetCenter()
                : target_entity->GetPosition();
            float padding = 1.2f;
            if (const std::optional<std::string> value = get_argument(request, "padding"))
            {
                if (!parse_float(*value, padding) || padding < 1.0f || padding > 4.0f)
                {
                    return json_error("padding must be between 1 and 4");
                }
            }

            const std::string view = to_lower_copy(get_argument(request, "view").value_or("perspective"));
            math::Vector3 camera_direction;
            if (view == "perspective")
            {
                camera_direction = math::Vector3(1.0f, 0.65f, -1.0f).Normalized();
            }
            else if (view == "front")
            {
                camera_direction = math::Vector3(0.0f, 0.0f, 1.0f);
            }
            else if (view == "back")
            {
                camera_direction = math::Vector3(0.0f, 0.0f, -1.0f);
            }
            else if (view == "left")
            {
                camera_direction = math::Vector3(-1.0f, 0.0f, 0.0f);
            }
            else if (view == "right")
            {
                camera_direction = math::Vector3(1.0f, 0.0f, 0.0f);
            }
            else if (view == "top")
            {
                camera_direction = math::Vector3(0.0f, 1.0f, 0.001f).Normalized();
            }
            else
            {
                return json_error("unknown viewport frame view");
            }

            const float fov_horizontal = camera->GetFovHorizontalRad();
            const float fov_vertical = camera->GetFovVerticalRad();
            if (
                !std::isfinite(fov_horizontal) ||
                !std::isfinite(fov_vertical) ||
                fov_horizontal <= 0.01f ||
                fov_vertical <= 0.01f
            )
            {
                return json_error("camera field of view is invalid");
            }
            const math::Quaternion rotation = math::Quaternion::FromLookRotation(camera_direction * -1.0f);
            const math::BoundingBox frame_bounds = has_bounds
                ? bounds
                : math::BoundingBox(target - math::Vector3::One, target + math::Vector3::One);
            const float distance =
                fit_camera_distance_to_bounds(
                    frame_bounds,
                    rotation,
                    fov_horizontal,
                    fov_vertical,
                    camera->GetNearPlane(),
                    padding
                );
            Entity* camera_entity = camera->GetEntity();
            const math::Vector3 position = target + camera_direction * distance;
            camera_entity->SetPosition(position);
            camera_entity->SetRotation(rotation);

            std::string json = command_camera_snapshot();
            if (!json.empty() && json.back() == '}')
            {
                json.pop_back();
                json += ",\"view\":" + json_string(view);
                json += ",\"target\":" + json_vector3(target);
                json += ",\"distance\":" + std::to_string(distance);
                json += ",\"padding\":" + std::to_string(padding);
                if (has_bounds)
                {
                    json += ",\"bounding_box\":" + json_bounding_box(bounds);
                }
                json += "}";
            }
            return json;
        }

        std::string command_camera_set_view(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            Camera* camera = World::GetCamera();
            if (camera == nullptr || camera->GetEntity() == nullptr)
            {
                return json_error("camera not found");
            }

            Entity* entity = camera->GetEntity();

            // in play mode the eye is a child of the player capsule, moving only the eye gets undone by the
            // controller and leaves the body behind (streaming then unloads its chunk and it falls), so move the body
            Physics* player = nullptr;
            if (!is_edit_mode())
            {
                if (Entity* parent = entity->GetParent())
                {
                    Physics* physics = parent->GetComponent<Physics>();
                    if (physics && physics->GetBodyType() == BodyType::Controller)
                    {
                        player = physics;
                    }
                }
                if (!player && !Engine::IsFlagSet(EngineMode::Paused))
                {
                    return json_error("camera view changes require edit mode, paused play mode, or a player controller camera");
                }
            }

            if (const std::optional<std::string> position = get_argument(request, "position"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*position, parsed))
                {
                    return json_error("invalid position");
                }
                if (player)
                {
                    Entity* body            = entity->GetParent();
                    const math::Vector3 eye = player->GetControllerTopLocal();
                    const math::Vector3 capsule_position = parsed - body->GetRotation() * eye;
                    player->SetBodyTransform(capsule_position, body->GetRotation(), false);
                    body->SetPosition(capsule_position);
                    entity->SetPositionLocal(eye);
                }
                else
                {
                    entity->SetPosition(parsed);
                }
            }

            if (const std::optional<std::string> rotation_euler = get_argument(request, "rotation_euler"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*rotation_euler, parsed))
                {
                    return json_error("invalid rotation_euler");
                }
                entity->SetRotation(math::Quaternion::FromEulerAngles(parsed));
            }
            else
            {
                // look_at is an accepted alias for target
                std::optional<std::string> target = get_argument(request, "target");
                if (!target)
                {
                    target = get_argument(request, "look_at");
                }

                if (target)
                {
                    math::Vector3 parsed;
                    if (!parse_vector3(*target, parsed))
                    {
                        return json_error("invalid target");
                    }
                    const math::Vector3 direction = parsed - entity->GetPosition();
                    if (direction.LengthSquared() <= std::numeric_limits<float>::epsilon())
                    {
                        return json_error("target must differ from camera position");
                    }
                    entity->SetRotation(math::Quaternion::FromLookRotation(direction));
                }
            }

            return command_camera_snapshot();
        }
    }

    std::string command_camera_snapshot()
    {
        if (ProgressTracker::IsLoading())
        {
            return json_error("world is loading");
        }

        Camera* camera = World::GetCamera();
        if (camera == nullptr || camera->GetEntity() == nullptr)
        {
            return json_error("camera not found");
        }

        Entity* entity = camera->GetEntity();
        std::string json = "{\"ok\":true";
        json += ",\"entity_id\":" + json_string(std::to_string(entity->GetObjectId()));
        json += ",\"entity_name\":" + json_string(entity->GetObjectName());
        json += ",\"position\":" + json_vector3(entity->GetPosition());
        json += ",\"forward\":" + json_vector3(entity->GetForward());
        json += ",\"right\":" + json_vector3(entity->GetRight());
        json += ",\"up\":" + json_vector3(entity->GetUp());
        json += "}";
        return json;
    }

    void Register()
    {
        RegisterMcpCommand("camera_snapshot", [](const McpRequest&) { return command_camera_snapshot(); });
        RegisterMcpCommand("camera_set_view", command_camera_set_view);
        RegisterMcpCommand("screenshot_take", command_screenshot_take);
#ifdef _WIN32
        RegisterMcpCommand("video_recording", command_video_recording);
#endif
        RegisterMcpCommand("viewport_frame", command_viewport_frame);
    }
}
