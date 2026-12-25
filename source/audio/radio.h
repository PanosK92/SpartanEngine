/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ====
#include <cstdint>
#include <string>
#include <vector>
//===============

namespace spartan
{
    class AudioSource;
}

// One receiver, played through the AudioSource it is attached to. A station is a folder of music or an
// internet stream. Everything that can block runs on a thread of its own, the audio thread only mixes.
namespace spartan::radio
{
    struct Station
    {
        std::string id;                  // stable between scans
        std::string name;
        std::string url;                 // set for an internet station
        std::vector<std::string> tracks; // set for a folder of music
    };

    enum class State : uint8_t
    {
        Off,
        Tuning,
        Playing,
        NoSignal
    };

    struct Status
    {
        State state = State::Off;
        std::string station;  // what the stream calls itself, empty when it does not say
        std::string title;
        std::string artist;
        float position = 0.0f;
        float duration = 0.0f; // 0 for a live stream
        float level    = 0.0f; // loudness of the program, 0 to 1
        float noise    = 0.0f; // how much static is heard, 0 to 1
    };

    // every subfolder with music in it is a station, and so is every link in the playlists beside them
    std::vector<Station> Scan(const std::string& folder);

    // the source has to outlive the attachment, or be detached before it goes
    void Attach(AudioSource* source);
    void Detach();

    // a folder station keeps broadcasting while the dial is elsewhere, coming back to it lands further on
    void Tune(const Station& station);
    void Off();
    void Skip();

    void SetVolume(float volume);
    // 1 is heard from the seats, 0 from outside a closed car
    void SetOpenness(float openness);

    Status GetStatus();

    // only http and https, stored in the folder's playlist. false when the text is no link or already there
    bool AddLink(const std::string& folder, const std::string& url);
    bool RemoveLink(const std::string& folder, const std::string& url);
    bool IsLink(const std::string& text);

    void Shutdown();
}
