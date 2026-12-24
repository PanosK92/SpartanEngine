/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "window.h"
#include "engine.h"
#include "game_manifest.h"
#include "../rendering/renderer.h"
#include "../rhi/device.h"
#include "../input/input.h"
#include "../xr/xr.h"
SP_WARNINGS_OFF
#include "../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//====================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan
{
    namespace
    {
        // device, instance and query pool creation depend on these, so they are frozen after the pre-init load
        unordered_map<const CVarVariant*, CVarVariant> startup_values;

        void startup_only(const CVarVariant& value)
        {
            auto it = startup_values.find(&value);
            if (it != startup_values.end() && value != it->second)
            {
                const_cast<CVarVariant&>(value) = it->second;
                SP_LOG_WARNING("This debug setting is read at startup, edit spartan.xml and restart");
            }
        }
    }

    TConsoleVar<bool> cvar_debug_validation_layer("debug.validation_layer", false, "api validation layer for error detection and debug messages", startup_only);
    TConsoleVar<bool> cvar_debug_gpu_assisted_validation("debug.gpu_assisted_validation", false, "gpu-based validation, extremely slow and breaks on first error", startup_only);
    TConsoleVar<bool> cvar_debug_log_to_file("debug.log_to_file", false, "write diagnostic and validation messages to a persistent log file");
    TConsoleVar<bool> cvar_debug_breadcrumbs("debug.breadcrumbs", false, "record gpu execution markers to find the cause of gpu crashes", startup_only);
    TConsoleVar<bool> cvar_debug_renderdoc("debug.renderdoc", false, "renderdoc integration for frame capture, disables ray tracing", startup_only);
    TConsoleVar<bool> cvar_debug_gpu_marking("debug.gpu_marking", false, "gpu debug markers, enable only while capturing with an external gpu debugger", startup_only);
    TConsoleVar<bool> cvar_debug_gpu_timing("debug.gpu_timing", true, "gpu timestamp queries for profiling", startup_only);
    TConsoleVar<bool> cvar_debug_shader_optimization("debug.shader_optimization", true, "shader compiler optimizations, applies to shaders compiled afterwards");
    TConsoleVar<bool> cvar_debug_steam("debug.steam", false, "initialize steamworks", startup_only);
    TConsoleVar<bool> cvar_debug_d3d12_async_compute("debug.d3d12_async_compute", true, "d3d12 only, run the compute queue as a real compute queue so it overlaps graphics, off falls back to a second direct queue", startup_only);

    namespace
    {
        bool m_has_loaded_user_settings = false;
        const char* file_path           = "settings/spartan.xml";
#if defined(_WIN32)
        constexpr const char* diagnostics_request = "settings/gpu_diagnostics.once";
#endif
        mutex session_mutex;
        unordered_map<string, string> session_values; // cvar name to the value spartan.xml keeps

        // a value this device or display cannot honour is changed by its callback as it loads (ray tracing, dlss, hdr, mesh shaders),
        // spartan.xml is shared by every backend, so it keeps what the user asked for until the user picks something else
        struct ClampedValue
        {
            string requested;
            string applied;
        };
        unordered_map<string, ClampedValue> clamped_values;

        void resolve_file_path()
        {
            file_path = Engine::IsProjectMode() && !GameManifest::IsPackaged() ? "settings/editor.xml" : "settings/spartan.xml";
        }

        // helper to convert cvar name to xml-safe name (e.g., "r.bloom" -> "r_bloom")
        string cvar_name_to_xml(const char* name)
        {
            string result(name);
            for (char& c : result)
            {
                if (c == '.')
                {
                    c = '_';
                }
            }
            return result;
        }

        bool is_debug_cvar(string_view name)
        {
            return name.starts_with("debug.");
        }

        // diagnostic views are temporary, persisting them poisons the next launch
        bool is_persisted_cvar(string_view name)
        {
            return name != "r.ray_traced_shadows" && name != "r.meshlet_visualize" && name != "r.cluster_visualize" && name != "r.fog.debug" && name != "r.watermark" && !name.starts_with("car.dirt") && name != "car.scratch" && !name.starts_with("showroom.");
        }

        // spartan.xml sections, in file order, a cvar lands in the first section whose name list contains it
        struct SettingsSection
        {
            const char* title;
            vector<string_view> names;
        };

        const vector<SettingsSection>& get_sections()
        {
            static const vector<SettingsSection> sections =
            {
                { "DEBUGGING - validation, profiling, markers and tooling",
                  { } },
                { "DISPLAY - output, resolution, upscaling and tonemapping",
                  { "r.hdr", "r.gamma", "r.vsync", "r.tonemapping", "r.resolution_output_match_viewport", "r.resolution_scale", "r.dynamic_resolution", "r.antialiasing_upsampling", "r.dlss_reactivity", "r.variable_rate_shading" } },
                { "LIGHTING - ambient occlusion, ray tracing and global illumination",
                  { "r.ssao", "r.ray_traced_sun_shadows", "r.ray_traced_local_shadows", "r.ray_traced_reflections",
                    "r.reflection_denoiser", "r.fidelityfx_reflections_stability", "r.ray_traced_gi", "r.rt_light_culling",
                    "r.split_rc.enabled", "r.split_rc.ray_rate", "r.split_rc.ray_mips", "r.split_rc.multibounce",
                    "r.split_rc.contact", "r.split_rc.specular", "r.split_rc.interval", "r.split_rc.previous_reflections",
                    "r.restir_pt", "r.restir_pt_emissive_pool", "r.restir_pt_scale", "r.restir_pt_reference" } },
                { "ATMOSPHERE - haze, mist and clouds",
                  { "r.atmosphere.mist_density", "r.atmosphere.mist_height", "r.atmosphere.ground_mist", "r.atmosphere.mist_variation", "r.atmosphere.cloud_motion" } },
                { "POST PROCESSING - camera and film effects",
                  { "r.bloom", "r.bloom_scatter", "r.motion_blur", "r.depth_of_field", "r.film_grain", "r.vhs", "r.chromatic_aberration", "r.dithering", "r.sharpness" } },
                { "GEOMETRY - mesh shaders, culling and level of detail",
                  { "r.mesh_shaders", "r.hiz_occlusion", "r.hiz_depth_bias", "r.meshlet_cull_skinned", "r.tree_wind_cache_entries" } },
                { "GRASS",
                  { "r.grass_specialized", "r.grass_track_radius", "r.grass_track_recovery" } },
                { "TEXTURES - streaming",
                  { "r.texture_streaming", "r.texture_streaming_budget_mb", "r.texture_streaming_upload_mb" } },
                { "EDITOR - viewport helpers and overlays",
                  { "r.grid", "r.transform_handle", "r.transform_snap", "r.transform_snap_translate", "r.transform_snap_rotate", "r.transform_snap_scale", "r.selection_outline", "r.entity_icons", "r.text_3d", "r.performance_metrics", "r.performance_usage", "r.performance_gpu_passes", "r.screenshot_ui", "r.screenshot_exr" } },
                { "DEBUG VIEWS - visualisations for inspecting the renderer",
                  { "r.wireframe", "r.aabb", "r.volumes", "r.picking_ray", "r.physics", "r.ragdoll", "r.meshlet_visualize", "r.cluster_visualize", "r.cluster_visualize_cap" } },
                { "AUDIO",
                  { } },
                { "OTHER - options without a section yet",
                  { } },
            };

            return sections;
        }

        size_t get_section_index(string_view name)
        {
            const vector<SettingsSection>& sections = get_sections();
            for (size_t i = 0; i < sections.size(); i++)
            {
                if (find(sections[i].names.begin(), sections[i].names.end(), name) != sections[i].names.end())
                {
                    return i;
                }
            }

            if (is_debug_cvar(name))
            {
                return 0;
            }
            if (name.starts_with("audio."))
            {
                return sections.size() - 2;
            }
            return sections.size() - 1;
        }

        string cvar_value_to_string(const CVarVariant& value)
        {
            return visit([](const auto& v) -> string
            {
                using T = decay_t<decltype(v)>;
                if constexpr (is_same_v<T, string>)
                {
                    return v;
                }
                else if constexpr (is_same_v<T, bool>)
                {
                    return v ? "true" : "false";
                }
                else if constexpr (is_same_v<T, float>)
                {
                    char buffer[32];
                    snprintf(buffer, sizeof(buffer), "%g", v);
                    return buffer;
                }
                else
                {
                    return to_string(v);
                }
            }, value);
        }

        void append_comment(pugi::xml_node& root, string text)
        {
            // xml comments cannot contain a double dash
            for (size_t pos = text.find("--"); pos != string::npos; pos = text.find("--"))
            {
                text.replace(pos, 2, "-");
            }
            root.append_child(pugi::node_comment).set_value((" " + text + " ").c_str());
        }

        void append_section(pugi::xml_node& root, const char* title)
        {
            append_comment(root, "==================================================================");
            append_comment(root, title);
            append_comment(root, "==================================================================");
        }

        void load_debug_cvars(const pugi::xml_node& root)
        {
            for (const auto& [name, cvar] : ConsoleRegistry::Get().GetAll())
            {
                if (is_debug_cvar(name))
                {
                    if (pugi::xml_node child = root.child(cvar_name_to_xml(string(name).c_str()).c_str()))
                    {
                        ConsoleRegistry::Get().SetValueFromString(name, child.text().as_string());
                    }
                }
            }
        }

        void lock_startup_cvars()
        {
            for (const auto& [name, cvar] : ConsoleRegistry::Get().GetAll())
            {
                if (is_debug_cvar(name) && cvar.m_on_change == startup_only)
                {
                    startup_values[cvar.m_value_ptr] = *cvar.m_value_ptr;
                }
            }
        }

        void save()
        {
            // throwaway agent and ci instances must not rewrite the user's settings
            if (Engine::IsHeadless())
            {
                return;
            }

            pugi::xml_document doc;

            // write settings
            append_comment(doc, "Spartan settings. The engine rewrites this file when it exits, so edit it while the engine is closed.");
            append_comment(doc, "Each option has a comment above it with what it does and its default. Delete the file to reset everything.");
            pugi::xml_node root = doc.append_child("Settings");
            {
                append_section(root, "WINDOW - window state and resolution");
                root.append_child("FullScreen").text().set(Window::IsFullScreen());
                root.append_child("IsMouseVisible").text().set(Input::GetMouseCursorVisible());

                // never persist hmd eye resolution, that poisons the next non-vr launch
                uint32_t output_w = static_cast<uint32_t>(Renderer::GetResolutionOutput().x);
                uint32_t output_h = static_cast<uint32_t>(Renderer::GetResolutionOutput().y);
                uint32_t render_w = static_cast<uint32_t>(Renderer::GetResolutionRenderRequested().x);
                uint32_t render_h = static_cast<uint32_t>(Renderer::GetResolutionRenderRequested().y);
                float viewport_w  = 0.0f;
                float viewport_h  = 0.0f;
                if (!Xr::TryGetPersistedDesktopResolution(output_w, output_h, render_w, render_h, viewport_w, viewport_h))
                {
                    if (Xr::GetStereoMode())
                    {
                        output_w = Window::GetWidthInPixels();
                        output_h = Window::GetHeightInPixels();
                        render_w = 1920;
                        render_h = 1080;
                    }
                }

                root.append_child("ResolutionOutputWidth").text().set(output_w);
                root.append_child("ResolutionOutputHeight").text().set(output_h);
                root.append_child("ResolutionRenderWidth").text().set(render_w);
                root.append_child("ResolutionRenderHeight").text().set(render_h);
                root.append_child("FPSLimit").text().set(Timer::GetFpsLimit());
                // every console variable, grouped by section and in section order
                const vector<SettingsSection>& sections = get_sections();
                vector<vector<pair<string_view, const ConsoleVariable*>>> grouped(sections.size());
                for (const auto& [name, cvar] : ConsoleRegistry::Get().GetAll())
                {
                    if (is_persisted_cvar(name))
                    {
                        grouped[get_section_index(name)].emplace_back(name, &cvar);
                    }
                }

                for (size_t i = 0; i < sections.size(); i++)
                {
                    vector<pair<string_view, const ConsoleVariable*>>& cvars = grouped[i];
                    if (cvars.empty())
                    {
                        continue;
                    }

                    // listed sections keep their authored order, the rest are alphabetical
                    const vector<string_view>& order = sections[i].names;
                    sort(cvars.begin(), cvars.end(), [&order](const auto& a, const auto& b)
                    {
                        const auto a_it = find(order.begin(), order.end(), a.first);
                        const auto b_it = find(order.begin(), order.end(), b.first);
                        return a_it != b_it ? a_it < b_it : a.first < b.first;
                    });

                    append_section(root, sections[i].title);
                    for (const auto& [name, cvar_ptr] : cvars)
                    {
                        const ConsoleVariable& cvar = *cvar_ptr;

                        string comment = cvar.m_hint.empty() ? string(name) : string(cvar.m_hint);
                        comment += " (default " + cvar_value_to_string(cvar.m_default_value);
                        comment += cvar.m_on_change == startup_only ? ", read at startup)" : ")";
                        append_comment(root, comment);

                        const bool dynamic_scale = name == "r.resolution_scale" && cvar_dynamic_resolution.GetValueAs<bool>();
                        string value             = dynamic_scale ? "1" : cvar_value_to_string(*cvar.m_value_ptr);
                        if (auto it = clamped_values.find(string(name)); it != clamped_values.end() && value == it->second.applied)
                        {
                            value = it->second.requested;
                        }
                        {
                            lock_guard<mutex> lock(session_mutex);
                            if (auto it = session_values.find(string(name)); it != session_values.end())
                            {
                                value = it->second;
                            }
                        }
                        root.append_child(cvar_name_to_xml(string(name).c_str()).c_str()).text().set(value.c_str());
                    }
                }
            }

            if (!doc.save_file(file_path))
            {
                SP_LOG_ERROR("Failed to save settings file: %s", file_path);
            }
        }

        void load()
        {
            // attempt to load file
            pugi::xml_document doc;
            if (!doc.load_file(file_path))
            {
                SP_LOG_ERROR("Failed to load XML file");
                return;
            }

            pugi::xml_node root = doc.child("Settings");

            // load settings
            {
                // Restoring a fullscreen play session would hide the editor and its loading UI.
                if (!Engine::IsFlagSet(EngineMode::EditorVisible) && root.child("FullScreen").text().as_bool())
                {
                    Window::FullScreen();
                }

                Input::SetMouseCursorVisible(root.child("IsMouseVisible").text().as_bool());
                Timer::SetFpsLimit(root.child("FPSLimit").text().as_float());

                int render_w = root.child("ResolutionRenderWidth").text().as_int();
                int render_h = root.child("ResolutionRenderHeight").text().as_int();
                int output_w = root.child("ResolutionOutputWidth").text().as_int();
                int output_h = root.child("ResolutionOutputHeight").text().as_int();

                // reject leftover openxr eye sizes (near-square, huge) so a bad save cannot stick
                if (output_w > 0 && output_h > 0)
                {
                    const float aspect = static_cast<float>(output_w) / static_cast<float>(output_h);
                    if (aspect > 0.85f && aspect < 1.15f && output_w >= 3000)
                    {
                        SP_LOG_WARNING(
                            "settings: discarding poisoned hmd resolution %dx%d, using window size",
                            output_w,
                            output_h
                        );
                        output_w = static_cast<int>(Window::GetWidthInPixels());
                        output_h = static_cast<int>(Window::GetHeightInPixels());
                        render_w = 1920;
                        render_h = 1080;
                    }
                }

                Renderer::SetResolutionRender(render_w, render_h);
                Renderer::SetResolutionOutput(output_w, output_h);
                bool dynamic_resolution = root.child("r_dynamic_resolution").text().as_bool();

                // Older builds persisted these short-lived grass defaults. Let the renderer's
                // new defaults replace that exact pair; preserve deliberately customized values.
                const bool legacy_grass_tracks =
                    root.child("r_grass_track_radius").text().as_float() == 8.0f &&
                    root.child("r_grass_track_recovery").text().as_float() == 1.5f;

                // load console variables from xml
                for (const auto& [name, cvar] : ConsoleRegistry::Get().GetAll())
                {
                    if (legacy_grass_tracks &&
                        (name == "r.grass_track_radius" || name == "r.grass_track_recovery"))
                    {
                        continue;
                    }
                    // Apply coupled values after their selectors, independent of registry iteration order.
                    if (name == "r.split_rc.specular" || name == "r.split_rc.previous_reflections")
                    {
                        continue;
                    }
                    // Ignore diagnostic views left in settings by older builds.
                    if (name == "r.fog.debug")
                    {
                        cvar_fog_debug.SetValue(0.0f);
                        continue;
                    }
                    // debug cvars were already read before initialization
                    if (is_persisted_cvar(name) && !is_debug_cvar(name))
                    {
                        pugi::xml_node child = root.child(cvar_name_to_xml(string(name).c_str()).c_str());
                        // Older Metal profiles stored an on/off switch for FidelityFX.
                        if (name == "r.reflection_denoiser" && !child)
                        {
                            if (const auto legacy = root.child("r_fidelityfx_reflections"))
                                ConsoleRegistry::Get().SetValueFromString(name, legacy.text().as_float() == 0.0f ? "0" : "2");
                            continue;
                        }
                        // Migrate old profiles per group so an explicit new value always wins.
                        const bool shadow_group = name == "r.ray_traced_sun_shadows" || name == "r.ray_traced_local_shadows";
                        if (shadow_group && !child)
                        {
                            child = root.child("r_ray_traced_shadows");
                        }
                        if (child)
                        {
                            if (name == "r.resolution_scale" && dynamic_resolution)
                            {
                                ConsoleRegistry::Get().SetValueFromString(string(name).c_str(), "1.0");
                            }
                            else
                            {
                                const string requested = child.text().as_string();
                                const bool parsed      = ConsoleRegistry::Get().SetValueFromString(string(name).c_str(), requested);
                                const string applied   = cvar_value_to_string(*cvar.m_value_ptr);
                                if (parsed && applied != requested)
                                {
                                    clamped_values[string(name)] = { requested, applied };
                                }
                            }
                        }
                        else if (name == "r.ray_traced_reflections" || shadow_group || name == "r.ray_traced_gi")
                        {
                            ConsoleRegistry::Get().SetValueFromString(string(name).c_str(), to_string(static_cast<float>(RHI_Device::Caps().ray_tracing)));
                        }
                    }
                }
                if (cvar_ray_traced_reflections.GetValue() == 2.0f)
                {
                    ConsoleRegistry::Get().SetValueFromString("r.split_rc.previous_reflections", root.child("r_split_rc_previous_reflections").text().as_string("1"));
                    ConsoleRegistry::Get().SetValueFromString("r.split_rc.specular", root.child("r_split_rc_specular").text().as_string("1"));
                }
            }

            m_has_loaded_user_settings = true;
        }
    }

    const char* Settings::GetFilePath()
    {
        return file_path;
    }

#if defined(_WIN32)
    bool Settings::RequestGpuDiagnostics()
    {
        // The reporter inherits the game or editor project's working directory.
        // An empty marker also works when the first launch failed before saving settings.
        FILE* request = nullptr;
        if (fopen_s(&request, diagnostics_request, "ab") != 0)
            return false;
        return fclose(request) == 0;
    }
#endif

    void Settings::LoadPreInitSettings()
    {
        resolve_file_path();

        pugi::xml_document doc;
        if (FileSystem::Exists(file_path) && doc.load_file(file_path))
        {
            pugi::xml_node root = doc.child("Settings");
            load_debug_cvars(root);
        }

#if defined(_WIN32)
        // Consume the request before creating the device. Even if the driver
        // fails again, the next start will use the original settings.
        if (!Engine::IsHeadless() && std::remove(diagnostics_request) == 0)
        {
            for (auto* option : { &cvar_debug_validation_layer, &cvar_debug_breadcrumbs, &cvar_debug_log_to_file })
            {
                MarkSessionOnly(string(option->GetName()));
                option->SetValue(true);
            }
            SP_LOG_INFO("One-time graphics diagnostics requested: validation layer, GPU breadcrumbs and file logging");
        }
#endif

        if (Engine::HasArgument("--validation"))
        {
            cvar_debug_validation_layer.SetValue(true);
        }

        lock_startup_cvars();
    }

    void Settings::Initialize()
    {
        resolve_file_path();
        if (FileSystem::Exists(file_path))
        {
            load();
        }
        else if (GameManifest::IsPackaged())
        {
            // a player's first launch (and every browser launch) starts without the developer overlay, settings can still turn it on
            cvar_performance_metrics.SetValue(0.0f);
        }

        // write right away so a missing or outdated file shows every option while the engine runs, not only after exit
        save();
    }
    
    void Settings::Shutdown()
    {
        save();
    }

    bool Settings::HasLoadedUserSettingsFromFile()
    {
        return m_has_loaded_user_settings;
    }

    void Settings::MarkSessionOnly(const string& name)
    {
        // A temporary legacy write changes both persisted keys. Snapshot their independent values.
        if (name == "r.ray_traced_shadows")
        {
            MarkSessionOnly("r.ray_traced_sun_shadows");
            MarkSessionOnly("r.ray_traced_local_shadows");
        }
        ConsoleVariable* cvar = ConsoleRegistry::Get().Find(name);
        if (!cvar)
        {
            return;
        }

        lock_guard<mutex> lock(session_mutex);
        session_values.try_emplace(name, cvar_value_to_string(*cvar->m_value_ptr));
    }

    void Settings::ClearSessionOnly(const string& name)
    {
        if (name == "r.ray_traced_shadows")
        {
            ClearSessionOnly("r.ray_traced_sun_shadows");
            ClearSessionOnly("r.ray_traced_local_shadows");
        }
        lock_guard<mutex> lock(session_mutex);
        session_values.erase(name);
    }

    bool Settings::IsSessionOnly(const string& name)
    {
        lock_guard<mutex> lock(session_mutex);
        return session_values.contains(name);
    }
}
