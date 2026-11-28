/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====
#include "pch.h"
#include "Event.h"
#include <mutex>
//================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        struct EventState
        {
            array<map<subscription_handle, subscriber>, static_cast<uint32_t>(EventType::Max)> subscribers;
            subscription_handle next_subscription_id = 1;
            // guards subscribe/unsubscribe/fire so components created on worker threads can subscribe safely
            mutex event_mutex;
        };

        EventState& get_event_state()
        {
            // intentionally immortal so late static destructors can unsubscribe safely during process exit
            static EventState* state = new EventState();
            return *state;
        }
    }

    void Event::Shutdown()
    {
        EventState& state = get_event_state();
        lock_guard<mutex> lock(state.event_mutex);

        for (map<subscription_handle, subscriber>& subscribers : state.subscribers)
        {
            subscribers.clear();
        }
        state.next_subscription_id = 1;
    }

    subscription_handle Event::Subscribe(const EventType event_type, subscriber&& function)
    {
        EventState& state = get_event_state();
        lock_guard<mutex> lock(state.event_mutex);

        subscription_handle handle = state.next_subscription_id++;
        state.subscribers[static_cast<uint32_t>(event_type)][handle] = std::forward<subscriber>(function);
        return handle;
    }

    void Event::Unsubscribe(const EventType event_type, subscription_handle handle)
    {
        EventState& state = get_event_state();
        lock_guard<mutex> lock(state.event_mutex);

        auto& subscribers = state.subscribers[static_cast<uint32_t>(event_type)];
        subscribers.erase(handle);
    }

    void Event::Fire(const EventType event_type, sp_variant data /*= 0*/)
    {
        // copy under lock so handlers can subscribe/unsubscribe during fire without deadlocking
        map<subscription_handle, subscriber> subscribers_copy;
        {
            EventState& state = get_event_state();
            lock_guard<mutex> lock(state.event_mutex);
            subscribers_copy = state.subscribers[static_cast<uint32_t>(event_type)];
        }

        for (const auto& [handle, subscriber_func] : subscribers_copy)
        {
            subscriber_func(data);
        }
    }
}
