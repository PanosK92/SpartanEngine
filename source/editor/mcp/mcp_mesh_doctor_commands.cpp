/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "editor_mcp_commands.h"
#include "editor.h"
#include "widgets/mesh_doctor_widget.h"
#include "file_system/file_system.h"
#include "rendering/renderer.h"
#include "world/world.h"
#include <algorithm>
//=====================================

//= NAMESPACES =========
using namespace std;
using namespace spartan;
//======================

namespace editor_mcp
{
    namespace
    {
        // a capture always lands in the library's thumbnail directory, a caller only names the file
        string capture_path(const string* requested)
        {
            string name = requested ? FileSystem::GetFileNameFromFilePath(*requested) : "mesh_doctor.png";
            if (FileSystem::GetExtensionFromFilePath(name) != ".png")
            {
                name += ".png";
            }
            return World::GetLibraryResourceDirectory() + "thumbnails/" + name;
        }

        // a single value, a comma separated list or a json array of strings
        vector<string> string_list(const string* value)
        {
            vector<string> values;
            string current;
            bool quoted  = false;
            bool escaped = false;
            const auto append = [&]()
            {
                const size_t first = current.find_first_not_of(" \t\r\n");
                const size_t last  = current.find_last_not_of(" \t\r\n");
                if (first != string::npos)
                {
                    values.push_back(current.substr(first, last - first + 1));
                    replace(values.back().begin(), values.back().end(), '\\', '/');
                }
                current.clear();
            };
            for (const char character : value ? *value : string())
            {
                if (escaped)
                {
                    current += character;
                    escaped  = false;
                }
                else if (quoted && character == '\\')
                {
                    escaped = true;
                }
                else if (character == '"')
                {
                    quoted = !quoted;
                }
                else if (!quoted && (character == ',' || character == '[' || character == ']'))
                {
                    append();
                }
                else
                {
                    current += character;
                }
            }
            append();
            return values;
        }

        string status_reply(MeshDoctor* doctor)
        {
            const MeshDoctor::Status status = doctor->GetStatus();
            string json = "{\"ok\":true,\"visible\":" + string(boolean(doctor->GetVisible()));
            json += ",\"loaded_path\":" + quote(status.loaded_path);
            json += ",\"selected_asset_id\":" + quote(status.asset_id);
            json += ",\"preview_entity_id\":" + quote(status.previewed_entity ? to_string(status.previewed_entity) : "");
            json += ",\"vertex_count\":" + to_string(status.vertices);
            json += ",\"index_count\":" + to_string(status.triangles * 3);
            json += ",\"triangle_count\":" + to_string(status.triangles);
            json += ",\"opening\":" + string(boolean(status.opening));
            json += ",\"optimized\":{\"ready\":" + string(boolean(status.light_triangles > 0 && !status.treating));
            json += ",\"working\":" + string(boolean(status.treating));
            json += ",\"triangle_count\":" + to_string(status.light_triangles);
            json += ",\"vertex_count\":" + to_string(status.light_vertices);
            json += ",\"strength\":" + to_string(status.strength);
            json += ",\"limit_mm\":" + to_string(status.tolerance * 1000.0f);
            json += ",\"moved_max_mm\":" + to_string(status.moved_max * 1000.0f);
            json += ",\"shading_turned_degrees\":" + to_string(status.bend_degrees) + "}";
            json += ",\"job\":{\"task\":" + quote(MeshDoctor::task_name(status.task));
            json += ",\"done\":" + to_string(status.done) + ",\"total\":" + to_string(status.total) + "}";
            json += ",\"scanned\":" + string(boolean(status.scanned)) + ",\"checked\":" + string(boolean(status.checked));
            json += ",\"show\":" + quote(MeshDoctor::show_name(status.show)) + ",\"look\":" + quote(MeshDoctor::look_name(status.look));
            json += ",\"yaw\":" + to_string(status.yaw) + ",\"pitch\":" + to_string(status.pitch) + ",\"zoom\":" + to_string(status.zoom);
            json += ",\"renderer_ready\":" + string(boolean(Renderer::IsSecondaryViewReady()));
            json += ",\"renderer_generation\":" + to_string(Renderer::GetSecondaryViewGeneration());
            json += ",\"message\":" + quote(status.message) + ",\"last_error\":" + quote(status.last_error) + "}";
            return json;
        }

        string entry_json(const mesh_doctor::Entry& entry)
        {
            string json = "{\"path\":" + quote(entry.path);
            json += ",\"verdict\":" + quote(mesh_doctor::verdict_name(entry.GetVerdict()));
            json += ",\"triangles\":" + to_string(entry.triangles) + ",\"vertices\":" + to_string(entry.vertices);
            json += ",\"parts\":" + to_string(entry.parts) + ",\"bytes\":" + to_string(entry.bytes);
            json += ",\"size_m\":" + to_string(entry.size) + ",\"density\":" + to_string(entry.density);
            json += ",\"average_edge_mm\":" + to_string(entry.edge * 1000.0f) + ",\"uses_in_world\":" + to_string(entry.uses);
            if (entry.checked && !entry.treated)
            {
                json += ",\"optimized_triangles\":" + to_string(entry.light_triangles) + ",\"optimized_vertices\":" + to_string(entry.light_vertices);
                json += ",\"can_go\":" + to_string(entry.SavedTriangles()) + ",\"can_go_share\":" + to_string(entry.SavedShare());
                json += ",\"limit_mm\":" + to_string(entry.tolerance * 1000.0f) + ",\"moved_max_mm\":" + to_string(entry.moved_max * 1000.0f);
                json += ",\"shading_turned_degrees\":" + to_string(entry.bend_degrees);
            }
            if (entry.treated)
            {
                json += ",\"original_triangles\":" + to_string(entry.original_triangles) + ",\"original_vertices\":" + to_string(entry.original_vertices) + ",\"original_bytes\":" + to_string(entry.original_bytes);
            }
            if (!entry.locked.empty())
            {
                json += ",\"locked\":" + quote(entry.locked);
            }
            return json + "}";
        }

        bool read_number(const McpRequest& request, const char* name, optional<float>& result, string& error)
        {
            const string* value = find(request, name);
            result              = value ? as_float(value) : nullopt;
            if (value && !result)
            {
                error = string(name) + " must be a finite number";
                return false;
            }
            return true;
        }

        uint64_t read_count(const McpRequest& request, const char* name, const uint64_t fallback)
        {
            const string* value = find(request, name);
            return value ? as_uint(value).value_or(fallback) : fallback;
        }

        bool read_backdrop(const McpRequest& request, Renderer_SecondaryViewBackdrop& backdrop, string& error)
        {
            const string* value = find(request, "backdrop");
            const string name   = value ? to_lower(*value) : "slate";
            if (name == "sky" || name == "auto")
            {
                backdrop = Renderer_SecondaryViewBackdrop::Sky;
            }
            else if (name == "charcoal")
            {
                backdrop = Renderer_SecondaryViewBackdrop::Charcoal;
            }
            else if (name == "paper")
            {
                backdrop = Renderer_SecondaryViewBackdrop::Paper;
            }
            else if (name == "slate")
            {
                backdrop = Renderer_SecondaryViewBackdrop::Slate;
            }
            else
            {
                error = "backdrop must be sky, charcoal, slate or paper";
                return false;
            }
            return true;
        }

        // camera, what is shown and how, shared by set_view and screenshot so one call can do all of it
        bool read_view(const McpRequest& request, MeshDoctor* doctor, string& error)
        {
            optional<float> yaw, pitch, zoom, focus_x, focus_y, strength;
            if (const string* value = find(request, "view"))
            {
                const string name = to_lower(*value);
                const struct { const char* name; float yaw; float pitch; } views[] =
                {
                    { "front",       0.0f,       0.0f  },
                    { "back",        3.1415927f, 0.0f  },
                    { "left",       -1.5707963f, 0.0f  },
                    { "right",       1.5707963f, 0.0f  },
                    { "top",         0.0f,       1.45f },
                    { "bottom",      0.0f,      -1.45f },
                    { "perspective", 0.65f,      0.35f }
                };
                const auto found = find_if(begin(views), end(views), [&](const auto& view) { return name == view.name; });
                if (found == end(views))
                {
                    error = "view must be front, back, left, right, top, bottom or perspective";
                    return false;
                }
                yaw   = found->yaw;
                pitch = found->pitch;
                zoom  = 1.0f;
                focus_x = focus_y = 0.0f;
            }
            optional<float> own_yaw, own_pitch, own_zoom, own_x, own_y;
            if (!read_number(request, "yaw", own_yaw, error) || !read_number(request, "pitch", own_pitch, error) || !read_number(request, "zoom", own_zoom, error) || !read_number(request, "focus_x", own_x, error) || !read_number(request, "focus_y", own_y, error) || !read_number(request, "strength", strength, error))
            {
                return false;
            }

            optional<MeshDoctor::Show> show;
            if (const string* value = find(request, "show"))
            {
                const string name = to_lower(*value);
                for (const MeshDoctor::Show option : { MeshDoctor::Show::Compare, MeshDoctor::Show::Original, MeshDoctor::Show::Light })
                {
                    if (name == MeshDoctor::show_name(option))
                    {
                        show = option;
                    }
                }
                if (!show)
                {
                    error = "show must be compare, original or optimized";
                    return false;
                }
            }
            optional<MeshDoctor::Look> look;
            if (const string* value = find(request, "look"))
            {
                const string name = to_lower(*value);
                for (const MeshDoctor::Look option : { MeshDoctor::Look::Clay, MeshDoctor::Look::Wireframe, MeshDoctor::Look::Moved, MeshDoctor::Look::Checker })
                {
                    if (name == MeshDoctor::look_name(option))
                    {
                        look = option;
                    }
                }
                if (!look)
                {
                    error = "look must be clay, wireframe, shape_change or uv_grid";
                    return false;
                }
            }
            doctor->SetView(own_yaw ? own_yaw : yaw, own_pitch ? own_pitch : pitch, own_zoom ? own_zoom : zoom, own_x ? own_x : focus_x, own_y ? own_y : focus_y);
            doctor->SetDisplay(show, look);
            if (strength)
            {
                doctor->SetStrength(*strength);
            }
            return true;
        }

        void add_command(Editor* editor, const char* name, function<string(MeshDoctor*, const McpRequest&)> handler)
        {
            add(name, [editor, handler = move(handler)](const McpRequest& request) -> string
            {
                MeshDoctor* doctor = editor->GetWidget<MeshDoctor>();
                if (!doctor)
                {
                    return failure("Mesh Doctor is not available");
                }
                // windows do not tick while the editor is hidden, finished jobs are picked up here then
                doctor->OnTick();
                return handler(doctor, request);
            });
        }

        // the files a call names, or every scanned one with a verdict
        vector<string> read_paths(MeshDoctor* doctor, const McpRequest& request)
        {
            vector<string> paths = string_list(find_any(request, { "paths", "path" }));
            if (const string* verdict = find(request, "verdict"); verdict && paths.empty())
            {
                for (const mesh_doctor::Entry& entry : doctor->GetEntries())
                {
                    if (to_lower(*verdict) == mesh_doctor::verdict_name(entry.GetVerdict()))
                    {
                        paths.push_back(entry.path);
                    }
                }
            }
            return paths;
        }
    }

    void register_mesh_doctor(Editor* editor)
    {
        add_command(editor, "mesh_doctor_open", [](MeshDoctor* doctor, const McpRequest& request)
        {
            doctor->SetPanelVisible(as_bool(find(request, "visible")).value_or(true));
            return status_reply(doctor);
        });

        add_command(editor, "mesh_doctor_status", [](MeshDoctor* doctor, const McpRequest&)
        {
            return status_reply(doctor);
        });

        add_command(editor, "mesh_doctor_scan", [](MeshDoctor* doctor, const McpRequest& request)
        {
            string error;
            if (as_bool(find(request, "stop")).value_or(false))
            {
                doctor->Stop();
            }
            else if (!doctor->Scan(error))
            {
                return failure(error);
            }
            return status_reply(doctor);
        });

        add_command(editor, "mesh_doctor_list", [](MeshDoctor* doctor, const McpRequest& request)
        {
            const MeshDoctor::Status status = doctor->GetStatus();
            if (!status.scanned)
            {
                return failure("nothing is scanned yet, call mesh_doctor_scan and wait until the job is done");
            }
            const string* query   = find(request, "query");
            const string* verdict = find(request, "verdict");
            const string* sorting = find(request, "sort");
            const string sort_by  = sorting ? to_lower(*sorting) : "can_go";
            const string text     = query ? to_lower(*query) : "";

            vector<const mesh_doctor::Entry*> found;
            uint64_t triangles = 0, saved = 0;
            string counts;
            for (int value = 0; value <= static_cast<int>(mesh_doctor::Verdict::Locked); value++)
            {
                const auto kind = static_cast<mesh_doctor::Verdict>(value);
                counts += string(value ? "," : "") + quote(mesh_doctor::verdict_name(kind)) + ":" + to_string(count_if(doctor->GetEntries().begin(), doctor->GetEntries().end(), [&](const mesh_doctor::Entry& entry) { return entry.GetVerdict() == kind; }));
            }
            for (const mesh_doctor::Entry& entry : doctor->GetEntries())
            {
                if ((verdict && to_lower(*verdict) != mesh_doctor::verdict_name(entry.GetVerdict())) || (!text.empty() && to_lower(entry.path).find(text) == string::npos))
                {
                    continue;
                }
                triangles += entry.triangles;
                saved     += entry.SavedTriangles();
                found.push_back(&entry);
            }
            const auto value = [&](const mesh_doctor::Entry* entry) -> double
            {
                return sort_by == "triangles" ? static_cast<double>(entry->triangles) : sort_by == "density" ? entry->density : sort_by == "size" ? entry->size : static_cast<double>(entry->SavedTriangles());
            };
            stable_sort(found.begin(), found.end(), [&](const auto* a, const auto* b) { return value(a) > value(b); });

            const size_t offset = static_cast<size_t>(read_count(request, "offset", 0));
            const size_t limit  = static_cast<size_t>(min<uint64_t>(500, read_count(request, "limit", 40)));
            string json = "{\"ok\":true,\"checked\":" + string(boolean(status.checked)) + ",\"total\":" + to_string(found.size()) + ",\"offset\":" + to_string(offset);
            json += ",\"triangles\":" + to_string(triangles) + ",\"can_go\":" + to_string(saved) + ",\"verdicts\":{" + counts + "},\"meshes\":[";
            for (size_t i = offset; i < min(found.size(), offset + limit); i++)
            {
                json += (i > offset ? "," : "") + entry_json(*found[i]);
            }
            return json + "]}";
        });

        add_command(editor, "mesh_doctor_select", [](MeshDoctor* doctor, const McpRequest& request)
        {
            const string* query = find_any(request, { "path", "asset_id", "id", "name" });
            string error;
            if (!doctor->Open(query ? *query : "", error))
            {
                return failure(error);
            }
            return status_reply(doctor);
        });

        add_command(editor, "mesh_doctor_preview_entity", [](MeshDoctor* doctor, const McpRequest& request)
        {
            const string* value         = find(request, "id");
            const optional<uint64_t> id = value ? as_uint(value) : nullopt;
            if (!id)
            {
                return failure("a valid entity id is required");
            }
            string error;
            if (!doctor->OpenEntity(*id, error))
            {
                return failure(error);
            }
            return status_reply(doctor);
        });

        add_command(editor, "mesh_doctor_set_view", [](MeshDoctor* doctor, const McpRequest& request)
        {
            string error;
            if (!read_view(request, doctor, error))
            {
                return failure(error);
            }
            return status_reply(doctor);
        });

        for (const bool restore : { false, true })
        {
            add_command(editor, restore ? "mesh_doctor_restore" : "mesh_doctor_apply", [restore](MeshDoctor* doctor, const McpRequest& request)
            {
                if (!as_bool(find(request, "confirm")).value_or(false))
                {
                    return failure("confirm=true is required, this writes over the mesh files (the originals are kept)");
                }
                string error;
                optional<float> strength;
                if (!read_number(request, "strength", strength, error))
                {
                    return failure(error);
                }
                if (strength)
                {
                    doctor->SetStrength(*strength);
                }
                const vector<string> paths = read_paths(doctor, request);
                if (!(restore ? doctor->Restore(paths, error) : doctor->Apply(paths, error)))
                {
                    return failure(error);
                }
                return status_reply(doctor);
            });
        }

        add_command(editor, "mesh_doctor_textures", [](MeshDoctor* doctor, const McpRequest& request)
        {
            string error;
            if (!doctor->HasScannedTextures() || as_bool(find(request, "rescan")).value_or(false))
            {
                if (doctor->GetStatus().task != MeshDoctor::Task::Textures && !doctor->ScanTextures(error))
                {
                    return failure(error);
                }
                return string("{\"ok\":true,\"ready\":false,\"message\":\"reading every texture, ask again when mesh_doctor_status shows the job is done\"}");
            }
            const bool all     = as_bool(find(request, "all")).value_or(false);
            const size_t limit = static_cast<size_t>(min<uint64_t>(500, read_count(request, "limit", 100)));
            size_t count = 0, oversized = 0, duplicates = 0;
            uint64_t bytes = 0, duplicate_bytes = 0;
            string list;
            for (const mesh_doctor::TextureEntry& texture : doctor->GetTextures())
            {
                const bool copy  = !texture.duplicate_of.empty();
                bytes           += texture.bytes;
                oversized       += texture.oversized ? 1 : 0;
                duplicates      += copy ? 1 : 0;
                duplicate_bytes += copy ? texture.bytes : 0;
                if ((all || copy || texture.oversized) && count < limit)
                {
                    list += string(count++ ? "," : "") + "{\"path\":" + quote(texture.path) + ",\"width\":" + to_string(texture.width) + ",\"height\":" + to_string(texture.height) + ",\"bytes\":" + to_string(texture.bytes) + ",\"oversized\":" + boolean(texture.oversized) + ",\"duplicate_of\":" + quote(texture.duplicate_of) + "}";
                }
            }
            return "{\"ok\":true,\"ready\":true,\"total\":" + to_string(doctor->GetTextures().size()) + ",\"bytes\":" + to_string(bytes) + ",\"oversized\":" + to_string(oversized) + ",\"duplicates\":" + to_string(duplicates) + ",\"duplicate_bytes\":" + to_string(duplicate_bytes) + ",\"textures\":[" + list + "]}";
        });

        add_command(editor, "mesh_doctor_screenshot", [](MeshDoctor* doctor, const McpRequest& request)
        {
            const string path     = capture_path(find_any(request, { "path", "filename", "file", "file_path", "name" }));
            const uint32_t width  = static_cast<uint32_t>(clamp<uint64_t>(read_count(request, "width", 1280), 128, 2048));
            const uint32_t height = static_cast<uint32_t>(clamp<uint64_t>(read_count(request, "height", 720), 128, 2048));
            Renderer_SecondaryViewBackdrop backdrop;
            string error;
            if (!read_backdrop(request, backdrop, error) || !read_view(request, doctor, error) || !doctor->Capture(path, width, height, backdrop, error))
            {
                return failure(error);
            }
            return "{\"ok\":true,\"ready\":false,\"async\":true,\"path\":" + quote(path) + ",\"width\":" + to_string(width) + ",\"height\":" + to_string(height) + ",\"generation\":" + to_string(Renderer::GetSecondaryViewRequestGeneration()) + "}";
        });
    }
}
