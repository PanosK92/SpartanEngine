/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==============================
#include "pch.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../audio/radio.h"
#include "../file_system/file_system.h"
#include "../rendering/materials/material.h"
#include "../ui/display_canvas.h"
#include "../world/entity.h"
#include "../world/components/audio_source.h"
#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_stdinc.h>
//=========================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    namespace
    {
        filesystem::path to_path(const string& text)
        {
            return filesystem::path(u8string(text.begin(), text.end()));
        }
    }

    void register_radio(lua_State* state)
    {
        visual::table table(state, "Radio");

        // Creates the folder when it is missing. An array of { id, name, link, tracks }.
        table["Scan"] = [](lua_State* lua, const string& folder) -> luau::Table
        {
            error_code error;
            filesystem::create_directories(to_path(folder), error);
            luau::Table stations = luau::create_table(lua);
            int index = 0;
            for (const radio::Station& station : radio::Scan(folder))
            {
                luau::Table entry = luau::create_table(lua);
                entry.set("id", station.id);
                entry.set("name", station.name);
                entry.set("link", station.url);
                luau::Table tracks = luau::create_table(lua);
                for (size_t i = 0; i < station.tracks.size(); ++i)
                {
                    tracks.set(static_cast<int>(i + 1), station.tracks[i]);
                }
                entry.set("tracks", tracks);
                stations.set(++index, entry);
            }
            return stations;
        };

        // The entity the sound comes from, nil takes the radio off it.
        table["Attach"] = [](std::optional<Entity*> entity)
        {
            Entity* target = entity.value_or(nullptr);
            radio::Attach(target ? target->AddComponent<AudioSource>() : nullptr);
        };

        table["Tune"] = [](luau::Table entry)
        {
            radio::Station station;
            station.id   = entry.get<std::optional<string>>("id").value_or("");
            station.name = entry.get<std::optional<string>>("name").value_or("");
            station.url  = entry.get<std::optional<string>>("link").value_or("");
            luau::Table tracks = entry.get<luau::Table>("tracks");
            if (tracks.valid())
            {
                for (int i = 1; i <= 100000; ++i)
                {
                    std::optional<string> track = tracks.get<std::optional<string>>(i);
                    if (!track)
                    {
                        break;
                    }
                    station.tracks.push_back(*track);
                }
            }
            radio::Tune(station);
        };

        table["Off"]         = []() { radio::Off(); };
        table["Skip"]        = []() { radio::Skip(); };
        table["SetVolume"]   = [](float volume) { radio::SetVolume(volume); };
        // 1 is heard from the seats, 0 from outside a closed car
        table["SetOpenness"] = [](float openness) { radio::SetOpenness(openness); };

        table["GetStatus"] = [](lua_State* lua) -> luau::Table
        {
            const radio::Status status = radio::GetStatus();
            constexpr const char* names[] = { "off", "tuning", "playing", "no_signal" };
            luau::Table entry = luau::create_table(lua);
            entry.set("state", string(names[static_cast<size_t>(status.state)]));
            entry.set("station", status.station);
            entry.set("title", status.title);
            entry.set("artist", status.artist);
            entry.set("position", status.position);
            entry.set("duration", status.duration);
            entry.set("level", status.level);
            entry.set("noise", status.noise);
            return entry;
        };

        table["AddLink"]    = [](const string& folder, const string& url) -> bool { return radio::AddLink(folder, url); };
        table["RemoveLink"] = [](const string& folder, const string& url) -> bool { return radio::RemoveLink(folder, url); };
        table["IsLink"]     = [](const string& text) -> bool { return radio::IsLink(text); };

        // Only folders, a script has no business starting programs.
        table["OpenFolder"] = [](const string& folder) -> bool
        {
            error_code error;
            const filesystem::path path = filesystem::absolute(to_path(folder), error);
            if (error || !filesystem::is_directory(path, error))
            {
                return false;
            }
            const u8string text = path.generic_u8string();
            FileSystem::OpenUrl("file:///" + string(text.begin(), text.end()));
            return true;
        };

        table["GetClipboard"] = []() -> string
        {
            char* text = SDL_GetClipboardText();
            string result = text ? string(text).substr(0, 2048) : string();
            SDL_free(text);
            return result;
        };

        visual::usertype<DisplayCanvas>(state, "DisplayCanvas",
            "New",       [](int width, int height) { return make_shared<DisplayCanvas>(static_cast<uint32_t>(max(width, 4)), static_cast<uint32_t>(max(height, 4))); },
            "Clear",     &DisplayCanvas::Clear,
            "Rect",      &DisplayCanvas::Rect,
            "Text",      [](DisplayCanvas& self, const string& text, float x, float y, float size, const Vector4& color, const string& font, std::optional<float> align) -> float
            {
                return self.Text(text, x, y, size, color, font, align.value_or(0.0f));
            },
            "TextWidth", &DisplayCanvas::TextWidth,
            "Dots",      [](DisplayCanvas& self, const string& text, float x, float y, float dot, const Vector4& color, const Vector4& off, std::optional<float> align) -> float
            {
                return self.Dots(text, x, y, dot, color, off, align.value_or(0.0f));
            },
            "DotsWidth", [](DisplayCanvas&, const string& text, float dot) -> float { return DisplayCanvas::DotsWidth(text, dot); },
            "HasDots",   [](DisplayCanvas&, const string& text) -> bool { return DisplayCanvas::HasDots(text); },
            "Upload",    &DisplayCanvas::Upload,
            "Apply",     [](DisplayCanvas& self, Material& material) { self.Apply(material); }
        );
    }
}
