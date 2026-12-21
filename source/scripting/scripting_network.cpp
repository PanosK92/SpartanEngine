/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "pch.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../network/network.h"
//=============================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan::scripting
{
    namespace
    {
        const char* event_type_name(NetworkEventType type)
        {
            switch (type)
            {
                case NetworkEventType::Connected:    return "connected";
                case NetworkEventType::Disconnected: return "disconnected";
                case NetworkEventType::Failed:       return "failed";
                default:                             return "message";
            }
        }

        bool valid_port(int port)
        {
            if (port < 1 || port > 65535)
            {
                SP_LOG_ERROR("Network: %d is not a valid port", port);
                return false;
            }
            return true;
        }
    }

    void register_network(lua_State* state)
    {
        visual::table table(state, "Network");

        table["Host"] = [](int port, std::optional<int> max_clients) -> bool
        {
            return valid_port(port) && Network::Host(static_cast<uint16_t>(port), static_cast<uint32_t>(max(1, max_clients.value_or(8))));
        };

        table["Connect"] = [](const string& address, int port) -> bool
        {
            return valid_port(port) && Network::Connect(address, static_cast<uint16_t>(port));
        };

        table["Disconnect"]  = &Network::Disconnect;
        table["IsServer"]    = &Network::IsServer;
        table["IsClient"]    = &Network::IsClient;
        table["IsConnected"] = &Network::IsConnected;
        table["GetLocalId"]  = &Network::GetLocalId;
        table["GetPingMs"]   = &Network::GetPingMs;

        table["GetPeers"] = [](lua_State* lua) -> luau::Table
        {
            const vector<int> peers = Network::GetPeers();
            auto result = luau::create_table(lua, static_cast<int>(peers.size()), 0);
            for (size_t i = 0; i < peers.size(); i++)
            {
                result.set(i + 1, peers[i]);
            }
            return result;
        };

        // reliable by default: delivered once and in order, unreliable messages may be lost or reordered
        table["Send"] = [](int peer, const string& message, std::optional<bool> reliable) -> bool
        {
            return Network::Send(peer, message, reliable.value_or(true));
        };

        table["Broadcast"] = [](const string& message, std::optional<bool> reliable, std::optional<int> except) -> bool
        {
            return Network::Broadcast(message, reliable.value_or(true), except.value_or(-1));
        };

        // { type = "connected" | "disconnected" | "failed" | "message", peer = id, data = string }, oldest first
        table["Poll"] = [](lua_State* lua) -> luau::Table
        {
            const vector<NetworkEvent> events = Network::Poll();
            auto result = luau::create_table(lua, static_cast<int>(events.size()), 0);
            for (size_t i = 0; i < events.size(); i++)
            {
                luau::Table event = luau::create_table(lua, 0, 3);
                event.set("type", event_type_name(events[i].type));
                event.set("peer", events[i].peer);
                event.set("data", events[i].data);
                result.set(i + 1, event);
            }
            return result;
        };

        table["ServerPeer"] = Network::server_peer;
    }
}
