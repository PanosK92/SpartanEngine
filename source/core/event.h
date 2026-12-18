/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========
#include <functional>
#include <variant>
#include <cstdint>
#include <map>
//===================

/*
HOW TO USE
==============================================================================================
To subscribe a function to an event -> SP_SUBSCRIBE_TO_EVENT(EVENT_ID, Handler);
To subscribe and store handle       -> auto handle = SP_SUBSCRIBE_TO_EVENT(EVENT_ID, Handler);
To unsubscribe from an event        -> SP_UNSUBSCRIBE_FROM_EVENT(EVENT_ID, handle);
To fire an event                    -> SP_FIRE_EVENT(EVENT_ID);
To fire an event with data          -> SP_FIRE_EVENT_DATA(EVENT_ID, Variant);

Note: This is a blocking event system
==============================================================================================
*/

//= MACROS ===============================================================================================
#define SP_EVENT_HANDLER_EXPRESSION(expression)        [this](spartan::sp_variant var)  { expression }
#define SP_EVENT_HANDLER_EXPRESSION_STATIC(expression) [](spartan::sp_variant var)      { expression }

#define SP_EVENT_HANDLER(function)                     [this](spartan::sp_variant var)  { function(); }
#define SP_EVENT_HANDLER_STATIC(function)              [](spartan::sp_variant var)      { function(); }
                                                                                     
#define SP_EVENT_HANDLER_VARIANT(function)             [this](spartan::sp_variant var)  { function(var); }
#define SP_EVENT_HANDLER_VARIANT_STATIC(function)      [](spartan::sp_variant var)      { function(var); }
                                                       
#define SP_FIRE_EVENT(event_enum)                      spartan::Event::Fire(event_enum)
#define SP_FIRE_EVENT_DATA(event_enum, data)           spartan::Event::Fire(event_enum, data)
                                                       
#define SP_SUBSCRIBE_TO_EVENT(event_enum, function)    spartan::Event::Subscribe(event_enum, function)
#define SP_UNSUBSCRIBE_FROM_EVENT(event_enum, handle)  spartan::Event::Unsubscribe(event_enum, handle)
//========================================================================================================

namespace spartan
{
    enum class EventType
    {
        // Renderer                    
        RendererOnFirstFrameCompleted, // The renderer has completed the first frame
        RendererOnShutdown,            // The renderer is about to shutdown
        // SDL                         
        Sdl,                           // An SDL event
        // Window                      
        WindowResized,                 // The window has been resized
        WindowFullScreenToggled,       // The window has been toggled to full screen
        // Display
        HdrToggled,                    // HDR output has been toggled on or off
        InputTicked,                   // input is current, world control has not run
        // World
        EntityRemoving,                // data: Entity*, valid for the synchronous notification
        WorldUnloading,                // world is about to drop the resource cache
        WorldLoaded,                   // a world finished loading and entities are ready
        WorldTicked,                   // entities and physics have ticked for this frame, rendering has not started
        WorldBeforeVisibility,         // physics poses are available, camera and render bounds have not been sampled
        // Max
        Max
    };

    class Entity;

    using sp_variant = std::variant<
        int,
        void*,
        std::vector<std::shared_ptr<Entity>>
    >;
    using subscriber = std::function<void(const sp_variant&)>;
    using subscription_handle = uint64_t;

    class Event
    {
    public:
        static void Shutdown();
        static subscription_handle Subscribe(const EventType event_type, subscriber&& function);
        static void Unsubscribe(const EventType event_type, subscription_handle handle);
        static void Fire(const EventType event_type, sp_variant data = 0);
    };
}
