/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#include "pch.h"
#include "car_physics.h"
#include "car_hud.h"
#include "../core/engine.h"
#include "car_telemetry.h"
#include "car.h"
#include "car_state.h"
#include "car_simulation.h"
#include "car_debug.h"
#include "../physics/physics_world.h"
#include <physx/extensions/PxD6Joint.h>
#include "car_presets.h"
#include "car_paints.h"
#include "ai_driver.h"
#include "../commands/console/console_commands.h"
#include "../world/world.h"
#include "../world/components/physics.h"
#include "../world/components/race_driver.h"
#include "../world/entity.h"
#include "imgui/source/imgui.h"
#include "widgets/viewport.h"
#include <algorithm>
#include <cstdio>
#include <string_view>
//==========================================

namespace spartan::car_hud
{
    namespace
    {
        // visual language shared by every panel in the hud
        constexpr float pi = 3.14159265f;

        const ImU32 accent_warn    = IM_COL32(255, 180, 50, 255);
        const ImU32 accent_ok      = IM_COL32(80, 200, 110, 255);
        const ImU32 accent_danger  = IM_COL32(220, 70, 70, 255);
        const ImU32 text_label     = IM_COL32(120, 130, 142, 255);

        // status pill, only drawn when state >= 'idle'. cross fades alpha based on a static per-tag timer
        enum class pill_state { off, idle, active };

        struct pill_anim
        {
            float alpha = 0.0f;
        };

        // accent is the colour the pill lights up with the instant the system engages, each system passes
        // its own so a glance tells you which one fired, gran turismo style tell tales
        void draw_status_pill(ImDrawList* dl, ImVec2 tl, const char* text, pill_state state, pill_anim& anim, float dt, ImU32 accent, float min_w = 0.0f, bool instant = false)
        {
            // off tell tales stay faintly visible so the driver always sees the full set of systems
            float target = (state == pill_state::active) ? 1.0f : (state == pill_state::idle ? 0.55f : 0.3f);
            if (instant)
            {
                // snap with no smoothing so a fast modulating system, like abs, visibly flickers
                anim.alpha = target;
            }
            else
            {
                float rate  = 14.0f; // snappy so an engaged system reads instantly
                anim.alpha += (target - anim.alpha) * std::clamp(dt * rate, 0.0f, 1.0f);
            }
            if (anim.alpha < 0.02f)
            {
                return;
            }

            ImVec2 ts    = ImGui::CalcTextSize(text);
            float pad_x  = 7.0f;
            float pad_y  = 3.0f;
            float box_w  = std::max(ts.x + pad_x * 2.0f, min_w);
            ImVec2 br(tl.x + box_w, tl.y + ts.y + pad_y * 2.0f);
            float text_x = tl.x + (box_w - ts.x) * 0.5f; // centred so a fixed width column stays tidy

            int  a      = (int)(anim.alpha * 255.0f);
            bool active = state == pill_state::active;

            // dark backing at a fixed opacity so a dim tell tale stays legible over bright road markings
            dl->AddRectFilled(tl, br, IM_COL32(10, 13, 18, 200), 4.0f);

            if (active)
            {
                // pull the accent channels apart so the fill, border and glow are all tints of the same hue
                int ar = (accent >> IM_COL32_R_SHIFT) & 0xFF;
                int ag = (accent >> IM_COL32_G_SHIFT) & 0xFF;
                int ab = (accent >> IM_COL32_B_SHIFT) & 0xFF;

                // soft pulsing glow around the pill so a freshly engaged system grabs the eye
                float pulse = 0.5f + 0.5f * sinf((float)ImGui::GetTime() * 8.0f);
                int   ga    = (int)(a * (0.2f + 0.35f * pulse));
                dl->AddRectFilled(ImVec2(tl.x - 2.0f, tl.y - 2.0f), ImVec2(br.x + 2.0f, br.y + 2.0f), IM_COL32(ar, ag, ab, ga), 6.0f);

                dl->AddRectFilled(tl, br, IM_COL32(ar, ag, ab, a * 3 / 5), 4.0f);
                dl->AddRect(tl, br, IM_COL32(ar, ag, ab, a), 4.0f, 1.0f);
                dl->AddText(ImVec2(text_x, tl.y + pad_y), IM_COL32(245, 250, 250, a), text);
            }
            else
            {
                // idle or disabled, dim grey so the tell tale is present but clearly not doing anything
                dl->AddRectFilled(tl, br, IM_COL32(60, 70, 82, a / 3), 4.0f);
                dl->AddRect(tl, br, IM_COL32(110, 120, 134, a), 4.0f, 1.0f);
                dl->AddText(ImVec2(text_x, tl.y + pad_y), IM_COL32(200, 210, 220, a), text);
            }
        }

        // tooltip with consistent formatting
        void hud_tooltip(const char* text)
        {
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip("%s", text);
            }
        }

        ImU32 lerp_color(ImU32 a, ImU32 b, float t)
        {
            t = std::clamp(t, 0.0f, 1.0f);
            auto channel = [&](int shift)
            {
                const float ca = static_cast<float>((a >> shift) & 0xFF);
                const float cb = static_cast<float>((b >> shift) & 0xFF);
                return static_cast<ImU32>(ca + (cb - ca) * t + 0.5f) << shift;
            };
            return channel(IM_COL32_R_SHIFT) | channel(IM_COL32_G_SHIFT) | channel(IM_COL32_B_SHIFT) | channel(IM_COL32_A_SHIFT);
        }

        ImU32 with_alpha(ImU32 color, int alpha)
        {
            return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(std::clamp(alpha, 0, 255)) << IM_COL32_A_SHIFT);
        }

        // the viewport while the editor shows, the whole window otherwise, in a 1080p design space
        bool hud_region(ImVec2& region_pos, ImVec2& region_size, float& scale)
        {
            const ImGuiViewport* main_viewport = ImGui::GetMainViewport();
            region_pos  = main_viewport->Pos;
            region_size = main_viewport->Size;
            const math::Vector2& vp_pos  = Viewport::GetScreenPosition();
            const math::Vector2& vp_size = Viewport::GetScreenSize();
            if (Engine::IsFlagSet(EngineMode::EditorVisible) && vp_size.x > 100.0f && vp_size.y > 100.0f)
            {
                region_pos  = ImVec2(vp_pos.x, vp_pos.y);
                region_size = ImVec2(vp_size.x, vp_size.y);
            }
            scale = std::clamp(std::min(region_size.y * 0.9f / 1080.0f, region_size.x / 2000.0f), 0.4f, 1.6f);
            return region_size.x >= 400 && region_size.y >= 300;
        }

        void draw_text_centered(ImDrawList* dl, ImFont* font, float size, ImVec2 center, ImU32 color, const char* text)
        {
            const ImVec2 text_size = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
            dl->AddText(font, size, ImVec2(center.x - text_size.x * 0.5f, center.y - text_size.y * 0.5f), color, text);
        }

        struct tachometer_state
        {
            float rpm         = 0.0f;
            float redline_rpm = 7000.0f;
            float max_rpm     = 7500.0f;
            float speed_kmh   = 0.0f;
            const char* gear  = "N";
            bool shifting     = false;
            bool limiter      = false;
            bool manual       = false;
        };

        // analog tachometer: needle sweeps 270 degrees clockwise from bottom left, gear lives in the hub, speed below it
        void draw_tachometer(ImDrawList* dl, ImFont* font, ImVec2 center, float radius, float scale, const tachometer_state& state, float dt)
        {
            const ImU32 cyan        = IM_COL32(104, 218, 255, 255);
            const ImU32 amber       = IM_COL32(255, 186, 64, 255);
            const ImU32 red         = IM_COL32(255, 64, 70, 255);
            const ImU32 green       = IM_COL32(90, 225, 120, 255);
            const ImU32 white       = IM_COL32(240, 245, 248, 255);
            const ImU32 needle_col  = IM_COL32(255, 96, 44, 255);
            const ImU32 tick_major  = IM_COL32(232, 238, 244, 255);
            const ImU32 tick_minor  = IM_COL32(150, 162, 175, 200);
            const float time        = static_cast<float>(ImGui::GetTime());

            // dial range rounds up past the rev limiter, labels thin out for high revving electric motors
            const float top_rpm    = std::max(state.redline_rpm + 500.0f, state.max_rpm);
            const float label_step = top_rpm <= 12000.0f ? 1000.0f : (top_rpm <= 24000.0f ? 2000.0f : 5000.0f);
            const float dial_max   = std::max(label_step * ceilf(top_rpm / label_step), 6000.0f);
            const float angle_min  = pi * 0.75f;
            const float sweep      = pi * 1.5f;
            auto rpm_to_angle = [&](float rpm)
            {
                return angle_min + sweep * std::clamp(rpm / dial_max, 0.0f, 1.0f);
            };
            auto polar = [&](float angle, float r)
            {
                return ImVec2(center.x + cosf(angle) * r, center.y + sinf(angle) * r);
            };

            // a needle has mass, so it chases the engine instead of teleporting
            static float needle_rpm = 0.0f;
            needle_rpm += (state.rpm - needle_rpm) * std::clamp(dt * 20.0f, 0.0f, 1.0f);
            const float needle_angle = rpm_to_angle(needle_rpm);
            const float near_redline = std::clamp((needle_rpm - state.redline_rpm * 0.85f) / (state.redline_rpm * 0.15f), 0.0f, 1.0f);

            // backplate
            for (int i = 0; i < 6; ++i)
            {
                dl->AddCircleFilled(ImVec2(center.x, center.y + 4.0f * scale), radius + (6 - i) * 2.0f * scale, IM_COL32(0, 0, 0, 10 + i * 4), 96);
            }
            dl->AddCircleFilled(center, radius, IM_COL32(9, 12, 16, 236), 96);
            dl->AddCircleFilled(center, radius * 0.97f, IM_COL32(16, 21, 27, 120), 96);
            dl->AddCircle(center, radius, IM_COL32(150, 166, 182, 120), 96, 1.5f * scale);
            dl->PathArcTo(center, radius - 2.5f * scale, pi * 1.15f, pi * 1.85f, 48);
            dl->PathStroke(IM_COL32(255, 255, 255, 28), 1.5f * scale);
            if (state.limiter)
            {
                const int alpha = static_cast<int>((0.5f + 0.5f * sinf(time * 30.0f)) * 220.0f);
                dl->AddCircle(center, radius + 1.5f * scale, with_alpha(red, alpha), 96, 3.0f * scale);
            }

            // redline zone sits under the ticks as a soft wedge
            const float angle_red = rpm_to_angle(state.redline_rpm);
            const float angle_max = angle_min + sweep;
            dl->PathArcTo(center, radius * 0.835f, angle_red, angle_max, 32);
            dl->PathStroke(with_alpha(red, 60 + static_cast<int>(near_redline * 70.0f)), radius * 0.09f);

            // live rpm arc around the rim, cyan through the band, amber approaching the redline, red past it
            const float arc_r  = radius * 0.945f;
            const float arc_th = 3.5f * scale;
            dl->PathArcTo(center, arc_r, angle_min, angle_max, 96);
            dl->PathStroke(IM_COL32(44, 52, 61, 190), arc_th);
            auto rpm_color = [&](float rpm)
            {
                const float f = rpm / std::max(state.redline_rpm, 1.0f);
                if (f < 0.72f)
                {
                    return cyan;
                }
                if (f < 0.94f)
                {
                    return lerp_color(cyan, amber, (f - 0.72f) / 0.22f);
                }
                return lerp_color(amber, red, (f - 0.94f) / 0.06f);
            };
            const float arc_step = pi / 90.0f;
            for (float a = angle_min; a < needle_angle; a += arc_step)
            {
                const float a_end = std::min(a + arc_step + 0.002f, needle_angle);
                const ImU32 col   = rpm_color((a - angle_min) / sweep * dial_max);
                dl->PathArcTo(center, arc_r, a, a_end, 3);
                dl->PathStroke(with_alpha(col, 46), arc_th * 3.2f);
                dl->PathArcTo(center, arc_r, a, a_end, 3);
                dl->PathStroke(col, arc_th);
            }

            // ticks and numerals
            const float minor_step  = label_step / 4.0f;
            const int   minor_count = static_cast<int>(dial_max / minor_step + 0.5f);
            const float tick_outer  = radius * 0.88f;
            const float label_size  = radius * 0.15f;
            const float label_r     = radius * 0.655f;
            for (int i = 0; i <= minor_count; ++i)
            {
                const float tick_rpm = i * minor_step;
                const bool  major    = i % 4 == 0;
                const bool  half     = i % 2 == 0;
                const bool  in_red   = tick_rpm >= state.redline_rpm - 1.0f;
                const float angle    = rpm_to_angle(tick_rpm);
                const float length   = radius * (major ? 0.13f : (half ? 0.085f : 0.05f));
                const ImU32 col      = in_red ? red : (major ? tick_major : tick_minor);
                dl->AddLine(polar(angle, tick_outer - length), polar(angle, tick_outer), col, (major ? 2.6f : 1.3f) * scale);
                if (major)
                {
                    char label[8];
                    snprintf(label, sizeof(label), "%d", static_cast<int>(tick_rpm / 1000.0f + 0.5f));
                    draw_text_centered(dl, font, label_size, polar(angle, label_r), in_red ? red : tick_major, label);
                }
            }
            draw_text_centered(dl, font, radius * 0.085f, ImVec2(center.x, center.y - radius * 0.46f), text_label, "x1000 RPM");

            // needle, a tapered blade that starts at the hub rim
            {
                const ImVec2 dir(cosf(needle_angle), sinf(needle_angle));
                const ImVec2 perp(-dir.y, dir.x);
                const float r_base = radius * 0.30f;
                const float r_tip  = radius * 0.92f;
                const float w_base = 3.8f * scale;
                const float w_tip  = 1.0f * scale;
                const ImVec2 base(center.x + dir.x * r_base, center.y + dir.y * r_base);
                const ImVec2 tip(center.x + dir.x * r_tip, center.y + dir.y * r_tip);
                dl->AddLine(base, tip, with_alpha(needle_col, 40), 10.0f * scale);
                const ImVec2 points[4] =
                {
                    ImVec2(base.x + perp.x * w_base, base.y + perp.y * w_base),
                    ImVec2(tip.x + perp.x * w_tip, tip.y + perp.y * w_tip),
                    ImVec2(tip.x - perp.x * w_tip, tip.y - perp.y * w_tip),
                    ImVec2(base.x - perp.x * w_base, base.y - perp.y * w_base)
                };
                dl->AddConvexPolyFilled(points, 4, needle_col);
            }

            // hub with the gear, its rim lights up while a shift is in progress
            const float hub_r = radius * 0.30f;
            dl->AddCircleFilled(center, hub_r + 3.0f * scale, IM_COL32(0, 0, 0, 120), 64);
            dl->AddCircleFilled(center, hub_r, IM_COL32(13, 17, 22, 255), 64);
            ImU32 hub_ring = IM_COL32(96, 112, 128, 200);
            if (state.limiter)
            {
                hub_ring = red;
            }
            else if (state.shifting)
            {
                hub_ring = amber;
            }
            dl->AddCircle(center, hub_r, hub_ring, 64, (state.shifting || state.limiter ? 2.5f : 1.5f) * scale);

            ImU32 gear_col = white;
            if (state.shifting)
            {
                gear_col = amber;
            }
            else if (state.gear[0] == 'R')
            {
                gear_col = amber;
            }
            else if (state.gear[0] == 'N')
            {
                gear_col = green;
            }
            draw_text_centered(dl, font, radius * 0.44f, ImVec2(center.x, center.y + radius * 0.01f), gear_col, state.gear);

            // digital speed under the hub
            char speed_text[16];
            snprintf(speed_text, sizeof(speed_text), "%.0f", state.speed_kmh);
            draw_text_centered(dl, font, radius * 0.27f, ImVec2(center.x, center.y + radius * 0.50f), white, speed_text);
            draw_text_centered(dl, font, radius * 0.085f, ImVec2(center.x, center.y + radius * 0.68f), text_label, "KM/H");

            // transmission mode tag in the gap at the bottom of the sweep
            {
                const char* mode      = state.manual ? "MANUAL" : "AUTO";
                const float mode_size = radius * 0.08f;
                const ImVec2 mode_ts  = font->CalcTextSizeA(mode_size, FLT_MAX, 0.0f, mode);
                const ImVec2 mode_c(center.x, center.y + radius * 0.84f);
                const ImVec2 tl(mode_c.x - mode_ts.x * 0.5f - 6.0f * scale, mode_c.y - mode_ts.y * 0.5f - 2.0f * scale);
                const ImVec2 br(mode_c.x + mode_ts.x * 0.5f + 6.0f * scale, mode_c.y + mode_ts.y * 0.5f + 2.0f * scale);
                const ImU32 mode_col  = state.manual ? amber : cyan;
                dl->AddRectFilled(tl, br, with_alpha(mode_col, 36), 3.0f * scale);
                dl->AddRect(tl, br, with_alpha(mode_col, 150), 3.0f * scale, 1.0f * scale);
                draw_text_centered(dl, font, mode_size, mode_c, mode_col, mode);
            }

            // shift lights above the dial: green, amber, red, then everything flashes at the shift point
            {
                const int   led_count = 10;
                const float led_r     = 4.2f * scale;
                const float row_w     = radius * 1.3f;
                const float row_y     = center.y - radius - 14.0f * scale;
                const float start_rpm = state.redline_rpm * 0.70f;
                const float shift_rpm = state.redline_rpm * 0.97f;
                const float lit       = std::clamp((state.rpm - start_rpm) / (shift_rpm - start_rpm), 0.0f, 1.0f) * led_count;
                const bool  flash     = state.rpm >= shift_rpm || state.limiter;
                const bool  flash_on  = fmodf(time * 12.0f, 2.0f) < 1.0f;
                for (int i = 0; i < led_count; ++i)
                {
                    const ImVec2 p(center.x - row_w * 0.5f + row_w * (i / static_cast<float>(led_count - 1)), row_y);
                    ImU32 col = i < 4 ? green : (i < 7 ? amber : red);
                    bool on   = static_cast<float>(i) < lit;
                    if (flash)
                    {
                        on  = flash_on;
                        col = red;
                    }
                    dl->AddCircleFilled(p, led_r + 1.5f * scale, IM_COL32(0, 0, 0, 150), 20);
                    if (on)
                    {
                        dl->AddCircleFilled(p, led_r * 2.4f, with_alpha(col, 50), 20);
                        dl->AddCircleFilled(p, led_r, col, 20);
                    }
                    else
                    {
                        dl->AddCircleFilled(p, led_r, IM_COL32(42, 48, 56, 220), 20);
                    }
                }
            }
        }

    } // anonymous namespace

    // ====================================================================================
    // driver hud, the always-on cockpit overlay
    // ====================================================================================

    void draw_driver_hud(Physics* physics, bool show_speedometer)
    {
        if (!physics)
        {
            return;
        }

        ImGuiIO& io = ImGui::GetIO();
        if (io.DisplaySize.x < 200.0f || io.DisplaySize.y < 200.0f)
        {
            return;
        }

        const math::Vector3 velocity = physics->GetLinearVelocity();
        const float speed_kmh        = velocity.Length() * 3.6f;
        const float engine_rpm       = CarPhysics::Get(*physics).GetEngineRPM();
        const float redline_rpm      = std::max(
            CarPhysics::Get(*physics).GetRedlineRPM(),
            1.0f
        );
        const bool turbo_enabled     = CarPhysics::Get(*physics).GetTurboEnabled();
        const float boost_bar        = CarPhysics::Get(*physics).GetBoostPressure();
        const bool is_shifting       = CarPhysics::Get(*physics).IsShifting();
        const char* gear_str         = CarPhysics::Get(*physics).GetCurrentGearString();
        const float handbrake        = CarPhysics::Get(*physics).GetVehicleHandbrake();

        const math::Vector2& vp_pos  = Viewport::GetScreenPosition();
        const math::Vector2& vp_size = Viewport::GetScreenSize();
        const ImGuiViewport* main_viewport = ImGui::GetMainViewport();
        float region_left            = main_viewport->Pos.x;
        float region_width           = main_viewport->Size.x;
        float region_height          = main_viewport->Size.y;
        float anchor_bottom          = main_viewport->Pos.y + main_viewport->Size.y;
        if (Engine::IsFlagSet(EngineMode::EditorVisible) && vp_size.x > 100.0f && vp_size.y > 100.0f)
        {
            region_left   = vp_pos.x;
            region_width  = vp_size.x;
            region_height = vp_size.y;
            anchor_bottom = vp_pos.y + vp_size.y;
        }

        const float scale = std::clamp(
            region_width / 1600.0f,
            0.90f,
            1.15f
        );
        const float margin   = 24.0f * scale;
        const float panel_h  = 150.0f * scale;
        const float panel_w  = std::min(
            560.0f * scale,
            region_width * 0.58f
        );
        const float window_h = panel_h + 54.0f * scale;
        const ImVec2 window_pos(
            region_left,
            anchor_bottom - window_h - margin
        );

        ImGui::SetNextWindowPos(
            window_pos,
            ImGuiCond_Always
        );
        ImGui::SetNextWindowSize(
            ImVec2(region_width, window_h),
            ImGuiCond_Always
        );
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));

        ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_NoDocking;

        if (gui::begin_game_window("##car_driver_hud", nullptr, flags))
        {
            ImDrawList* dl = gui::game_draw_list();
            ImVec2 origin = ImGui::GetCursorScreenPos();
            ImVec2 panel_tl(
                origin.x + (region_width - panel_w) * 0.5f,
                origin.y + 48.0f * scale
            );
            ImVec2 panel_br(
                panel_tl.x + panel_w,
                panel_tl.y + panel_h
            );

            const ImU32 cyan       = IM_COL32(104, 218, 255, 255);
            const ImU32 red        = IM_COL32(255, 72, 78, 255);
            ImFont* font           = ImGui::GetFont();

            // bottom right cluster, sized from the viewport height so it reads the same on any aspect
            const float dial_scale  = std::clamp(region_height / 1080.0f, 0.75f, 1.5f);
            const float dial_radius = 128.0f * dial_scale;
            const ImVec2 dial_center(
                origin.x + region_width - margin - dial_radius,
                anchor_bottom - margin - dial_radius
            );

            // keep every dial digit resident at its raster size, a new glyph mid drive must not grow and upload the atlas
            for (const float size : {dial_radius * 0.44f, dial_radius * 0.27f, dial_radius * 0.15f})
            {
                ImFontBaked* baked = font->GetFontBaked(size);
                for (const char c : std::string_view("0123456789NRP-"))
                {
                    baked->FindGlyph(static_cast<ImWchar>(c));
                }
            }

            auto draw_text = [&](
                const char* text,
                float size,
                ImVec2 position,
                ImU32 color
            )
            {
                dl->AddText(
                    font,
                    size * scale,
                    position,
                    color,
                    text
                );
            };

            static pill_anim abs_anim;
            static pill_anim tcs_anim;
            static pill_anim drs_anim;
            static pill_anim hbrk_anim;
            static pill_anim turbo_anim;
            static pill_anim lock_anim;

            const bool abs_on     = CarPhysics::Get(*physics).GetAbsEnabled();
            const bool abs_active = CarPhysics::Get(*physics).IsAbsActiveAny();
            const bool abs_grab   =
                abs_active &&
                CarPhysics::Get(*physics).GetAbsPhase() >= 0.5f;
            const bool tcs_on     = CarPhysics::Get(*physics).GetTcEnabled();
            const bool tcs_active = CarPhysics::Get(*physics).IsTcActive();
            const bool drs_on     = CarPhysics::Get(*physics).GetDrsEnabled();
            const bool drs_active = CarPhysics::Get(*physics).GetDrsActive();
            const bool hbrk_active = handbrake > 0.1f;
            const bool lock_active = CarPhysics::Get(*physics).IsBurnoutActive();
            const bool turbo_active =
                turbo_enabled &&
                boost_bar > 0.5f;

            const pill_state abs_state =
                abs_active
                ? (abs_grab ? pill_state::active : pill_state::idle)
                : (abs_on ? pill_state::idle : pill_state::off);
            const pill_state tcs_state =
                tcs_active
                ? pill_state::active
                : (tcs_on ? pill_state::idle : pill_state::off);
            const pill_state drs_state =
                drs_active
                ? pill_state::active
                : (drs_on ? pill_state::idle : pill_state::off);
            const pill_state turbo_state =
                turbo_active
                ? pill_state::active
                : (turbo_enabled ? pill_state::idle : pill_state::off);
            const pill_state hbrk_state =
                hbrk_active
                ? pill_state::active
                : pill_state::idle;
            const pill_state lock_state =
                lock_active
                ? pill_state::active
                : pill_state::idle;

            // tell tales stack up beside the dial, or run along the bottom edge when the telemetry hud owns the speedometer
            const float pill_w   = 54.0f * scale;
            const float pill_gap = 6.0f * scale;
            const float pill_h   = ImGui::GetTextLineHeight() + 6.0f;
            float pill_y =
                panel_br.y -
                24.0f * scale;
            float pill_x =
                origin.x +
                region_width -
                margin -
                pill_w;
            if (show_speedometer)
            {
                pill_x = dial_center.x - dial_radius - 18.0f * scale - pill_w;
                pill_y = dial_center.y + dial_radius - pill_h;
            }

            auto add_pill = [&](
                const char* text,
                pill_state state,
                pill_anim& animation,
                ImU32 color,
                bool instant
            )
            {
                draw_status_pill(
                    dl,
                    ImVec2(pill_x, pill_y),
                    text,
                    state,
                    animation,
                    io.DeltaTime,
                    color,
                    pill_w,
                    instant
                );
                if (show_speedometer)
                {
                    pill_y -= pill_h + pill_gap;
                }
                else
                {
                    pill_x -= pill_w + pill_gap;
                }
            };

            add_pill(
                "HBRK",
                hbrk_state,
                hbrk_anim,
                accent_danger,
                false
            );
            add_pill(
                "LOCK",
                lock_state,
                lock_anim,
                accent_danger,
                false
            );
            add_pill(
                "DRS",
                drs_state,
                drs_anim,
                accent_ok,
                false
            );
            add_pill(
                "TCS",
                tcs_state,
                tcs_anim,
                IM_COL32(255, 218, 72, 255),
                false
            );
            add_pill(
                "ABS",
                abs_state,
                abs_anim,
                accent_warn,
                abs_active
            );
            if (turbo_enabled)
            {
                add_pill(
                    "BOOST",
                    turbo_state,
                    turbo_anim,
                    cyan,
                    false
                );
            }

            if (show_speedometer)
            {
                car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();

                tachometer_state tach;
                tach.rpm         = engine_rpm;
                tach.redline_rpm = redline_rpm;
                tach.max_rpm     = simulation ? simulation->get_max_rpm() : redline_rpm * 1.07f;
                tach.speed_kmh   = speed_kmh;
                tach.gear        = gear_str ? gear_str : "N";
                tach.shifting    = is_shifting;
                tach.limiter     = simulation && simulation->get_rev_limiter_active();
                tach.manual      = CarPhysics::Get(*physics).GetManualTransmission();
                draw_tachometer(dl, font, dial_center, dial_radius, dial_scale, tach, io.DeltaTime);

                if (simulation)
                {
                    const auto& condition = simulation->get_condition();
                    char service_text[96];
                    snprintf(service_text, sizeof(service_text), "OIL %.0f%%  %.0f C   CHASSIS %.0f%%",
                        condition.oil_quality * 100.0f, condition.oil_temperature, condition.chassis_quality * 100.0f);
                    draw_text(service_text, 11.0f, ImVec2(origin.x + margin, panel_tl.y - 38.0f * scale),
                        condition.oil_quality < 0.25f ? red : cyan);
                    if (simulation->get_nitrous_flow() > 0.0f)
                    {
                        snprintf(service_text, sizeof(service_text), "N  NITROUS %.2f KG%s", condition.nitrous_kg,
                            simulation->get_nitrous_delivery() > 0.0f ? "  INJECTING" : "");
                        draw_text(service_text, 11.0f, ImVec2(origin.x + margin, panel_tl.y - 20.0f * scale), cyan);
                    }
                }

                // boost readout tops the tell tale column
                if (turbo_enabled)
                {
                    char boost_text[24];
                    snprintf(boost_text, sizeof(boost_text), "%.1f BAR", boost_bar);
                    const ImVec2 boost_size = font->CalcTextSizeA(11.0f * scale, FLT_MAX, 0.0f, boost_text);
                    draw_text(boost_text, 11.0f, ImVec2(pill_x + (pill_w - boost_size.x) * 0.5f, pill_y + pill_h - boost_size.y), boost_bar > 2.0f ? red : cyan);
                }
            }

        }
        ImGui::End();

        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

    static void draw_simulated_systems(Physics* physics);

    static Car* draw_car_rows(Car* viewed)
    {
        Car* chosen = nullptr;
        for (Car* car : Car::GetAll())
        {
            Entity* root = car ? car->GetRootEntity() : nullptr;
            if (!root || !root->IsActive() || !car->IsDrivable()) continue;
            const bool current = car == viewed;
            const char* role = current ? (car->IsOccupied() ? "Driving" : "Watching") :
                (car->IsExternallyControlled() ? "Watch" : "Drive");
            ImGui::PushID(car);
            const float height = ImGui::GetFrameHeight();
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##car", current, 0, ImVec2(0, height)) && !current)
                chosen = car;
            const float right = pos.x + ImGui::GetItemRectSize().x - 8;
            const float y = pos.y + ImGui::GetStyle().FramePadding.y;
            auto* dl = ImGui::GetWindowDrawList();
            const float label = right - ImGui::CalcTextSize(role).x;
            dl->PushClipRect(pos, ImVec2(label - 8, pos.y + height), true);
            dl->AddText(ImVec2(pos.x + 6, y), telemetry::ink, car->GetDisplayName().c_str());
            dl->PopClipRect();
            dl->AddText(ImVec2(label, y), current ? telemetry::cyan : telemetry::muted, role);
            ImGui::PopID();
        }
        return chosen;
    }

    Car* draw_car_picker()
    {
        ImGui::SetNextWindowSize(ImVec2(330, 350), ImGuiCond_FirstUseEver);
        Car* chosen = nullptr;
        if (gui::begin_game_window("Cars  /  F3###car_picker", nullptr, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings))
            chosen = draw_car_rows(nullptr);
        ImGui::End();
        return chosen;
    }

    static void draw_setup(Car* car_instance, car::Simulation& simulation, telemetry::vehicle_options& options)
    {
        ImGui::SeparatorText("Vehicle");
        ImGui::SetNextItemWidth(-1);
        const char* name = options.selected >= 0 ? options.names[options.selected].c_str() : "Current model";
        ImGui::BeginDisabled(!car_instance->GetModelPickerEnabled());
        if (ImGui::BeginCombo("##model", name))
        {
            for (int i = 0; i < static_cast<int>(options.names.size()); ++i)
            {
                const bool selected = i == options.selected;
                if (ImGui::Selectable(options.names[i].c_str(), selected)) options.selected = i;
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        int mode = options.full_simulation ? 0 : 1;
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##simulation", &mode, "Full physics\0Traffic physics\0"))
            options.full_simulation = mode == 0;
        ImGui::SetNextItemWidth(-1);
        ImGui::Combo("##visualization", &options.visualization, "Full car\0Physics skeleton\0Physics meshes\0");
        bool collision = options.visualization != 0 && options.collision;
        if (ImGui::Checkbox("Show collision hull", &collision))
        {
            options.collision = collision;
            if (collision && options.visualization == 0) options.visualization = 1;
        }

        ImGui::SeparatorText("Cold tire pressure");
        ImGui::BeginDisabled(!options.full_simulation);
        const auto& spec = simulation.get_spec();
        const auto& base = simulation.get_base_spec();
        bool split = spec.rear_tire_pressure > 0;
        if (ImGui::Checkbox("Separate axles", &split))
            simulation.set_axle_tire_pressures(spec.tire_pressure, split ? spec.tire_pressure : 0.0f);
        ImGui::SameLine();
        if (ImGui::Button("Default"))
            simulation.set_axle_tire_pressures(base.tire_pressure, base.rear_tire_pressure);

        const auto pressure_slider = [](const char* id, const char* format, float& psi)
        {
            ImGui::SetNextItemWidth(-1);
            return ImGui::SliderFloat(id, &psi, 0.05f * telemetry::psi_per_bar, 4.0f * telemetry::psi_per_bar, format, ImGuiSliderFlags_AlwaysClamp);
        };
        float front = spec.tire_pressure * telemetry::psi_per_bar;
        if (spec.rear_tire_pressure > 0)
        {
            float rear = spec.rear_tire_pressure * telemetry::psi_per_bar;
            if (pressure_slider("##front_psi", "Front  %.1f PSI", front))
                simulation.set_axle_tire_pressures(front / telemetry::psi_per_bar, spec.rear_tire_pressure);
            if (pressure_slider("##rear_psi", "Rear  %.1f PSI", rear))
                simulation.set_axle_tire_pressures(spec.tire_pressure, rear / telemetry::psi_per_bar);
        }
        else if (pressure_slider("##psi", "All  %.1f PSI", front))
        {
            simulation.set_tire_pressure(front / telemetry::psi_per_bar);
        }
        ImGui::EndDisabled();

        ImGui::SeparatorText("Camera");
        bool shake = car_instance->GetCameraShake();
        if (ImGui::Checkbox("Camera shake", &shake)) car_instance->SetCameraShake(shake);
        hud_tooltip("Adds road, wind and head motion. Mounted cameras always follow the chassis.");
        bool speed = car_instance->GetCameraSpeedEffects();
        if (ImGui::Checkbox("Speed effects", &speed)) car_instance->SetCameraSpeedEffects(speed);
    }

    static void draw_recovery(Car* car_instance)
    {
        ImGui::BeginDisabled(!car_instance->CanRecover());
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(22, 101, 116, 255));
        if (ImGui::Button("Reset & repair here     [R]", ImVec2(-1, ImGui::GetFrameHeight() * 1.25f)))
            car_instance->Recover();
        ImGui::PopStyleColor();
        hud_tooltip("Stop, repair and right this car here. Keeps your heading.");
        ImGui::EndDisabled();
    }

    static int driving_aid_slider(const char* label, int level, bool active, const char* hint)
    {
        ImGui::TableNextColumn();
        ImGui::PushID(label);
        active = active && level > 0;
        // Keep both lines of controls compact. The slider's entire width accepts input.
        char format[48];
        snprintf(format, sizeof(format), "%s   %s", label, level ? "%d / 5" : "Off");
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, IM_COL32(48, 100, 119, 255));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, IM_COL32(39, 112, 134, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, active ? telemetry::green : telemetry::ink);
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderInt("##level", &level, 0, 5, format, ImGuiSliderFlags_NoInput);
        ImGui::PopStyleColor(3);
        if (active)
        {
            const ImVec2 pos = ImGui::GetItemRectMin();
            const float height = ImGui::GetItemRectSize().y;
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + height * 0.4f, pos.y + height * 0.5f),
                height * 0.11f, ImGui::GetColorU32(telemetry::green));
        }
        if (ImGui::BeginItemTooltip())
        {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 23.0f);
            ImGui::TextUnformatted(hint);
            ImGui::Spacing();
            ImGui::TextUnformatted("0 turns this aid off. The green dot marks an intervention.");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        ImGui::PopID();
        return level;
    }

    static void draw_driving_controls(Car* car_instance, Physics* physics, const telemetry::snapshot& s)
    {
        auto& vehicle = CarPhysics::Get(*physics);
        auto& simulation = *vehicle.GetVehicleSimulation();
        auto& spec = simulation.get_spec();
        draw_recovery(car_instance);
        ImGui::SeparatorText("Driving aids");
        ImGui::BeginDisabled(!s.full_simulation || car_instance->IsExternallyControlled());
        ImGui::PushID(physics);
        ImGui::PushID(s.name.c_str());
        if (ImGui::BeginTable("##assists", 2, ImGuiTableFlags_SizingStretchSame))
        {
            const int abs_level = driving_aid_slider("ABS", s.abs_level, s.abs_active,
                "Anti-lock braking\n1 allows more tire slip. 5 keeps more grip available for steering.");
            if (abs_level != s.abs_level) simulation.set_abs_level(abs_level);
            const int tc_level = driving_aid_slider("Traction", s.tc_level, s.tc_active,
                "Traction control\n1 allows more wheelspin. 5 cuts torque earlier and more strongly.");
            if (tc_level != s.tc_level) simulation.set_tc_level(tc_level);
            const int stability_level = driving_aid_slider("Stability", s.stability_level, s.stability_active,
                "Stability control\n1 allows more rotation. 5 intervenes earlier with individual brakes and engine torque.");
            if (stability_level != s.stability_level) simulation.set_stability_level(stability_level);
            const int steering_level = driving_aid_slider("Steering", s.steering_level, s.steering_active,
                "Steering assistance\nHigher levels limit steering more at speed and add more countersteer in slides.\nDirect steering wheel input bypasses this aid.");
            if (steering_level != s.steering_level) simulation.set_steering_level(steering_level);

            auto toggle = [](const char* label, bool enabled, bool active = false)
            {
                ImGui::TableNextColumn();
                if (active) ImGui::PushStyleColor(ImGuiCol_Text, telemetry::green);
                const bool changed = ImGui::Checkbox(label, &enabled);
                if (active) ImGui::PopStyleColor();
                return changed;
            };
            if (toggle("Auto shift", s.automatic)) vehicle.SetManualTransmission(s.automatic);
            if (toggle("DRS", s.drs_enabled, s.drs_active)) vehicle.SetDrsEnabled(!s.drs_enabled);
            if (toggle("Turbo", s.turbo)) vehicle.SetTurboEnabled(!s.turbo);
            if (spec.part_time_4wd)
            {
                const bool engaged = simulation.active_drivetrain() == 2;
                if (toggle("4WD", engaged)) simulation.set_four_wheel_drive(!engaged);
                hud_tooltip("Stop the car and wheels to switch between rear drive and four-wheel drive.");
            }
            ImGui::EndTable();
        }
        ImGui::PopID();
        ImGui::PopID();
        ImGui::EndDisabled();
        if (!s.full_simulation) ImGui::TextWrapped("Choose Full physics in Setup to enable assists and detailed telemetry.");
        else if (car_instance->IsExternallyControlled()) ImGui::TextWrapped("Take control of this car to change its driving aids.");

        ImGui::SeparatorText("Lighting");
        int lights = static_cast<int>(car_instance->GetHeadlights());
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.58f);
        if (ImGui::Combo("##lights", &lights, "Headlights off\0Low beam\0High beam\0"))
            car_instance->SetHeadlights(static_cast<CarHeadlights>(lights));
        ImGui::SameLine();
        bool rear = car_instance->GetRearLamps();
        if (ImGui::Checkbox("Rear", &rear)) car_instance->SetRearLamps(rear);
    }

    Car* draw_telemetry_hud(Car* car_instance, Physics* physics)
    {
        if (!car_instance || !physics || !CarPhysics::Get(*physics).GetVehicleSimulation())
            return draw_car_picker();

        // Switching to a car later in the tick order must not submit the same window twice.
        static int frame = -1;
        if (frame == ImGui::GetFrameCount()) return nullptr;
        frame = ImGui::GetFrameCount();
        car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
        const auto& spec = simulation->get_spec();
        telemetry::snapshot s;
        s.vehicle_id = physics->GetObjectId();
        s.name = spec.name;
        s.gear = CarPhysics::Get(*physics).GetCurrentGearString();
        s.differential = CarPhysics::Get(*physics).GetDiffTypeName();
        s.speed = physics->GetLinearVelocity().Length() * 3.6f;
        s.rpm = CarPhysics::Get(*physics).GetEngineRPM();
        s.redline = CarPhysics::Get(*physics).GetRedlineRPM();
        s.boost = CarPhysics::Get(*physics).GetBoostPressure();
        s.boost_max = CarPhysics::Get(*physics).GetBoostMaxPressure();
        s.throttle = CarPhysics::Get(*physics).GetVehicleThrottle();
        s.brake = CarPhysics::Get(*physics).GetVehicleBrake();
        s.steering = CarPhysics::Get(*physics).GetVehicleSteering();
        s.handbrake = CarPhysics::Get(*physics).GetVehicleHandbrake();
        s.lateral_g = simulation->get_lateral_accel() / 9.81f;
        s.longitudinal_g = simulation->get_longitudinal_accel() / 9.81f;
        s.torque = simulation->get_engine_output_torque();
        s.motor_kw = simulation->get_motor_power_kw();
        s.clutch = simulation->get_clutch();
        s.hybrid = spec.electric_enabled && spec.battery_capacity_kwh > 0;
        const auto& battery = simulation->get_hybrid_state();
        s.battery_soc = s.hybrid ? battery.energy_j / (spec.battery_capacity_kwh * 3600000.0f) : 0;
        s.battery_temp = battery.temperature;
        s.battery_kw = battery.electrical_power_w * 0.001f;
        s.battery_hot = spec.battery_derate_temp;
        const auto& aero = simulation->get_aero_debug();
        s.aero_valid = aero.valid;
        s.drag = aero.drag_force.magnitude();
        // signed, a positive lift coefficient makes lift and reads negative here
        s.front_downforce = aero.front_downforce_n;
        s.rear_downforce = aero.rear_downforce_n;
        s.ride_height = aero.ride_height;
        s.optimal_temp = spec.tire_optimal_temp;
        s.temp_range = spec.tire_temp_range;
        s.tc_reduction = CarPhysics::Get(*physics).GetTcReduction();
        s.distance = simulation->get_distance_m();
        s.abs_level = simulation->get_abs_level();
        s.tc_level = simulation->get_tc_level();
        s.stability_level = simulation->get_stability_level();
        s.steering_level = simulation->get_steering_level();
        s.abs_active = simulation->is_abs_active_any();
        s.tc_active = simulation->is_tc_active();
        s.stability_active = simulation->get_assist_state().stability_active;
        s.steering_active = simulation->is_steering_assist_active();
        s.automatic = !CarPhysics::Get(*physics).GetManualTransmission();
        s.drs_enabled = CarPhysics::Get(*physics).GetDrsEnabled();
        s.drs_active = CarPhysics::Get(*physics).GetDrsActive();
        s.turbo = CarPhysics::Get(*physics).GetTurboEnabled();
        s.shifting = CarPhysics::Get(*physics).IsShifting();
        s.limiter = simulation->get_rev_limiter_active();
        s.engine_running = simulation->get_engine_running();
        s.full_simulation = car_instance->GetVehicleSimMode() == VehicleSimMode::Full;
        const WheelIndex indices[] = {WheelIndex::FrontLeft, WheelIndex::FrontRight, WheelIndex::RearLeft, WheelIndex::RearRight};
        for (int i = 0; i < 4; ++i)
        {
            auto& w = s.wheels[i];
            const auto& physical = simulation->get_wheel_state(i);
            const WheelIndex index = indices[i];
            w.grounded = CarPhysics::Get(*physics).IsWheelGrounded(index);
            w.abs = CarPhysics::Get(*physics).IsAbsActive(index);
            for (int zone = 0; zone < 3; ++zone)
                w.surface[zone] = CarPhysics::Get(*physics).GetWheelSurfaceTemp(index, zone);
            w.core = CarPhysics::Get(*physics).GetWheelCoreTemp(index);
            w.pressure = physical.pressure_bar;
            w.wear = CarPhysics::Get(*physics).GetWheelWear(index);
            w.damage = physical.damage;
            w.load = CarPhysics::Get(*physics).GetWheelTireLoad(index);
            w.saturation = physical.tire_saturation;
            w.compression = CarPhysics::Get(*physics).GetWheelCompression(index);
            w.slip_ratio = CarPhysics::Get(*physics).GetWheelSlipRatio(index);
            w.slip_angle = CarPhysics::Get(*physics).GetWheelSlipAngle(index) * 180.0f / pi;
            w.brake_temp = CarPhysics::Get(*physics).GetWheelBrakeTemp(index);
            w.brake_efficiency = CarPhysics::Get(*physics).GetWheelBrakeEfficiency(index);
            w.road = simulation->get_surface_name(physical.contact_surface);
            w.surface_grip = physical.surface_grip;
            w.surface_rolling = physical.surface_rolling;
            w.mixed_surface = physical.mixed_surface;
        }

        static telemetry::history history;
        telemetry::vehicle_options options;
        std::vector<const car::car_definition*> definitions;
        for (const auto& entry : car::preset_registry)
        {
            if (entry.definition == car_instance->GetDefinition())
                options.selected = static_cast<int>(definitions.size());
            options.names.emplace_back(entry.name);
            definitions.push_back(entry.definition);
        }
        const int previous_selection = options.selected;
        options.full_simulation = s.full_simulation;
        options.visualization = static_cast<int>(car_instance->GetVisualizationPreset());
        options.collision = car_instance->GetSkeletonShowCollision();
        const double now = ImGui::GetTime();
        history.update(s, now);
        // same region as the driver hud: the editor viewport when the editor is visible, otherwise the whole window
        const ImGuiViewport* main_viewport = ImGui::GetMainViewport();
        ImVec2 region_pos = main_viewport->Pos;
        ImVec2 region_size = main_viewport->Size;
        const math::Vector2& vp_pos = Viewport::GetScreenPosition();
        const math::Vector2& vp_size = Viewport::GetScreenSize();
        if (Engine::IsFlagSet(EngineMode::EditorVisible) && vp_size.x > 100.0f && vp_size.y > 100.0f)
        {
            region_pos = ImVec2(vp_pos.x, vp_pos.y);
            region_size = ImVec2(vp_size.x, vp_size.y);
        }
        if (region_size.x < 400 || region_size.y < 300)
            return draw_car_picker();

        // One movable window. Keep the saved position relative to the game viewport when the editor toggles.
        const float unit = std::clamp(std::min(region_size.y / 780.0f, ImGui::GetFontSize() / 16.0f), 0.9f, 1.4f);
        ImGui::PushFont(nullptr, 16 * unit);
        const ImVec2 limit(region_size.x - 16, region_size.y - 16);
        const ImVec2 initial(std::min(368 * unit, limit.x), std::min(496 * unit, limit.y));
        static ImVec2 offset(region_size.x - initial.x - 16, region_size.y * 0.075f);
        static ImVec2 size = initial;
        offset.x = std::clamp(offset.x, 8.0f, std::max(8.0f, region_size.x - size.x - 8));
        offset.y = std::clamp(offset.y, 8.0f, std::max(8.0f, region_size.y - size.y - 8));
        ImGui::SetNextWindowViewport(main_viewport->ID);
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
            ImGui::SetNextWindowPos(ImVec2(region_pos.x + offset.x, region_pos.y + offset.y));
        ImGui::SetNextWindowSize(initial, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(330 * unit, limit.x), std::min(255 * unit, limit.y)), limit);
        ImGui::PushStyleVar(ImGuiStyleVar_TabMinWidthBase, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10 * unit);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(13 * unit, 10 * unit));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5 * unit);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * unit, 5 * unit));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(7 * unit, 6 * unit));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(10, 18, 27, 243));
        ImGui::PushStyleColor(ImGuiCol_TitleBg, IM_COL32(19, 35, 48, 248));
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive, IM_COL32(23, 53, 66, 255));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, telemetry::cyan);
        ImGui::PushStyleColor(ImGuiCol_Text, telemetry::ink);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, telemetry::track);
        ImGui::PushStyleColor(ImGuiCol_TabSelected, IM_COL32(26, 89, 105, 255));
        bool open = true;
        Car* chosen = nullptr;
        auto& style = ImGui::GetStyle();
        const auto previous_menu_position = style.WindowMenuButtonPosition;
        style.WindowMenuButtonPosition = ImGuiDir_Left;
        const bool visible = gui::begin_game_window("Driving panel    /    F3###driving_panel", &open,
            ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        style.WindowMenuButtonPosition = previous_menu_position;
        const auto pos = ImGui::GetWindowPos();
        offset = ImVec2(pos.x - region_pos.x, pos.y - region_pos.y);
        size = ImGui::GetWindowSize();
        if (visible)
        {
            const float width = ImGui::GetContentRegionAvail().x;
            telemetry::painter dash{ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), unit};
            telemetry::draw_dashboard(dash, width / unit, s);
            ImGui::Dummy(ImVec2(width, 66 * unit));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4 * unit, 5 * unit));
            if (ImGui::BeginTabBar("##drive_tabs", ImGuiTabBarFlags_FittingPolicyShrink))
            {
                auto tab = [unit](const char* name, auto draw)
                {
                    if (!ImGui::BeginTabItem(name)) return;
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * unit, 5 * unit));
                    if (ImGui::BeginChild(name, ImVec2(0, 0)))
                        draw();
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::EndTabItem();
                };
                tab("Live", [&]
                {
                    if (s.full_simulation)
                        telemetry::draw_live(s);
                    else
                        telemetry::draw_instruments(s, history, now);
                    draw_recovery(car_instance);
                });
                tab("Data", [&]
                {
                    telemetry::draw_instruments(s, history, now);
                    bool recording = simulation->get_log_to_file();
                    if (ImGui::Checkbox("Record CSV", &recording)) simulation->set_log_to_file(recording);
                    hud_tooltip("Starting a recording replaces the previous CSV.");
                    if (recording) ImGui::TextWrapped("%s", simulation->get_telemetry_path().c_str());
                });
                tab("Drive", [&] { draw_driving_controls(car_instance, physics, s); });
                tab("Setup", [&] { draw_setup(car_instance, *simulation, options); });
                tab("Systems", [&] { draw_simulated_systems(physics); });
                tab("Cars", [&] { chosen = draw_car_rows(car_instance); });
                ImGui::EndTabBar();
            }
            ImGui::PopStyleVar();
        }
        ImGui::End();
        ImGui::PopStyleColor(7);
        ImGui::PopStyleVar(6);
        ImGui::PopFont();
        if (!open) car_instance->SetShowTelemetry(false);

        // A model change rebuilds vehicle resources. Apply it only after drawing and
        // do not use the old simulation/spec references again in this frame.
        if (options.selected != previous_selection && options.selected >= 0 &&
            options.selected < static_cast<int>(definitions.size()))
            car_instance->LoadDefinition(definitions[options.selected]);
        const VehicleSimMode mode = options.full_simulation ? VehicleSimMode::Full : VehicleSimMode::Cheap;
        if (mode != car_instance->GetVehicleSimMode())
            car_instance->SetVehicleSimMode(mode);
        const CarVisualizationPreset view = static_cast<CarVisualizationPreset>(options.visualization);
        if (view != car_instance->GetVisualizationPreset())
            car_instance->SetVisualizationPreset(view);
        if (options.collision != car_instance->GetSkeletonShowCollision())
            car_instance->SetSkeletonShowCollision(options.collision);
        return chosen;
    }

    Car* draw_race_hud(Car* viewed)
    {
        struct Entrant
        {
            RaceDriver* driver = nullptr;
            Car* car           = nullptr;
            const AiDriver* ai = nullptr;
            float progress     = 0.0f;
            float speed_ms     = 0.0f;
            Color paint        = Color(0.8f, 0.8f, 0.8f, 1.0f);
            std::string label;
        };

        std::vector<Entrant> entrants;
        for (Entity* entity : World::GetRaceDriverCandidates())
        {
            RaceDriver* driver = entity && entity->IsActive() ? entity->GetComponent<RaceDriver>() : nullptr;
            if (!driver)
            {
                continue;
            }
            Car* car           = driver->GetCar();
            const AiDriver* ai = car ? car->GetAiDriver() : nullptr;
            if (!car || !ai)
            {
                continue;
            }
            const AiDriverStats& stats = ai->GetStats();
            Entrant e;
            e.driver   = driver;
            e.car      = car;
            e.ai       = ai;
            e.progress = stats.travelled;
            e.speed_ms = stats.speed_kmh / 3.6f;
            e.paint    = driver->GetPaintColor();
            e.label    = car->GetDisplayName();
            entrants.push_back(std::move(e));
        }

        if (entrants.empty())
        {
            return nullptr;
        }

        std::sort(entrants.begin(), entrants.end(), [](const Entrant& a, const Entrant& b)
        {
            return a.progress > b.progress;
        });

        ImVec2 region_pos;
        ImVec2 region_size;
        float scale = 1.0f;
        if (!hud_region(region_pos, region_size, scale))
        {
            return nullptr;
        }

        static bool collapsed  = false;
        const float margin     = 24.0f;
        const float panel_w    = 356.0f;
        const float header_h   = 28.0f;
        const float diff_h     = 32.0f;
        const float col_h      = 18.0f;
        const float row_h      = 23.0f;
        const size_t max_rows  = std::min<size_t>(entrants.size(), 8u);
        const float panel_h    = collapsed ? header_h : (header_h + diff_h + col_h + row_h * static_cast<float>(max_rows) + 10.0f);
        const float panel_x    = margin;
        const float panel_y    = 8.0f;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.22f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.32f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.45f));
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;

        Car* chosen = nullptr;
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
        ImGui::SetNextWindowPos(ImVec2(region_pos.x + panel_x * scale, region_pos.y + panel_y * scale), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(panel_w * scale, panel_h * scale), ImGuiCond_Always);
        if (gui::begin_game_window("##race_hud", nullptr, flags))
        {
            const telemetry::painter panel{ ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), scale, IM_COL32(14, 22, 31, 208) };
            panel.rect(0, 0, panel_w, panel_h, panel.fill, 10);

            // Header: title, live difficulty badge, restart & collapse buttons
            const AiDifficulty active_diff = RaceDriver::GetCurrentRaceDifficulty();
            panel.text(12, 7, 13, telemetry::cyan, "AI RACE");
            panel.text(76, 8, 12, telemetry::amber, AiDifficultyDisplayName(active_diff));

            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (!collapsed)
            {
                if (viewed)
                {
                    const bool telem_on = viewed->GetShowTelemetry();
                    const float tx = panel_w - 144.0f;
                    const float ty = 4.0f;
                    const float tw = 54.0f;
                    const float th = 20.0f;
                    ImGui::SetCursorScreenPos(panel.point(tx, ty));
                    if (ImGui::Selectable("##race_telem", telem_on, ImGuiSelectableFlags_None, ImVec2(tw * scale, th * scale)))
                    {
                        viewed->SetShowTelemetry(!telem_on);
                    }
                    if (telem_on)
                    {
                        dl->AddRectFilled(panel.point(tx, ty), panel.point(tx + tw, ty + th), IM_COL32(83, 216, 229, 45), 4 * scale);
                    }
                    dl->AddRect(panel.point(tx, ty), panel.point(tx + tw, ty + th), telem_on ? telemetry::cyan : IM_COL32(53, 73, 90, 200), 4 * scale);
                    panel.text(tx + 7.0f, ty + 4.0f, 11, telem_on ? telemetry::ink : IM_COL32(190, 205, 215, 255), "TELEM");
                }

                const float rx = panel_w - 86.0f;
                const float ry = 4.0f;
                const float rw = 54.0f;
                const float rh = 20.0f;
                ImGui::SetCursorScreenPos(panel.point(rx, ry));
                if (ImGui::Selectable("##race_reset", false, ImGuiSelectableFlags_None, ImVec2(rw * scale, rh * scale)))
                {
                    RaceDriver::RestartAllRaces();
                }
                dl->AddRect(panel.point(rx, ry), panel.point(rx + rw, ry + rh), IM_COL32(53, 73, 90, 200), 4 * scale);
                panel.text(rx + 8.0f, ry + 4.0f, 11, IM_COL32(190, 205, 215, 255), "RESET");
            }

            {
                const float cx = panel_w - 26.0f;
                const float cy = 4.0f;
                const float cw = 18.0f;
                const float ch = 20.0f;
                ImGui::SetCursorScreenPos(panel.point(cx, cy));
                if (ImGui::Selectable("##race_collapse", false, ImGuiSelectableFlags_None, ImVec2(cw * scale, ch * scale)))
                {
                    collapsed = !collapsed;
                }
                dl->AddRect(panel.point(cx, cy), panel.point(cx + cw, cy + ch), IM_COL32(53, 73, 90, 200), 4 * scale);
                panel.text(cx + 5.0f, cy + 3.0f, 13, telemetry::ink, collapsed ? "+" : "-");
            }

            if (!collapsed)
            {
                // Difficulty selector bar
                panel.line(10, header_h, panel_w - 10, header_h, IM_COL32(53, 73, 90, 160));
                static constexpr const char* tier_labels[5] = { "ROOKIE", "CLUB", "PRO", "EXPERT", "SENNA" };
                const float btn_y   = header_h + 5.0f;
                const float btn_h   = 21.0f;
                const float gap     = 4.0f;
                const float total_w = panel_w - 20.0f;
                const float btn_w   = (total_w - gap * 4.0f) / 5.0f;
                for (int i = 0; i < 5; ++i)
                {
                    const AiDifficulty tier = static_cast<AiDifficulty>(i);
                    const bool selected     = tier == active_diff;
                    const float bx          = 10.0f + static_cast<float>(i) * (btn_w + gap);
                    ImGui::PushID(100 + i);
                    ImGui::SetCursorScreenPos(panel.point(bx, btn_y));
                    if (ImGui::Selectable("##diff", selected, ImGuiSelectableFlags_None, ImVec2(btn_w * scale, btn_h * scale)))
                    {
                        RaceDriver::SetAllDifficulty(tier);
                    }
                    const ImVec2 bmin = panel.point(bx, btn_y);
                    const ImVec2 bmax = panel.point(bx + btn_w, btn_y + btn_h);
                    if (selected)
                    {
                        dl->AddRectFilled(bmin, bmax, IM_COL32(83, 216, 229, 45), 4 * scale);
                    }
                    const ImU32 edge   = selected ? telemetry::cyan : IM_COL32(53, 73, 90, 190);
                    dl->AddRect(bmin, bmax, edge, 4 * scale);
                    const float fsize  = 11.0f * scale;
                    const ImVec2 tsize = ImGui::GetFont()->CalcTextSizeA(fsize, FLT_MAX, 0, tier_labels[i]);
                    const ImVec2 tpos  = ImVec2((bmin.x + bmax.x - tsize.x) * 0.5f, (bmin.y + bmax.y - tsize.y) * 0.5f);
                    dl->AddText(nullptr, fsize, tpos, selected ? telemetry::ink : IM_COL32(165, 180, 192, 255), tier_labels[i]);
                    ImGui::PopID();
                }

                // Column header
                const float col_y = header_h + diff_h;
                panel.line(10, col_y, panel_w - 10, col_y, IM_COL32(53, 73, 90, 140));
                panel.text(12, col_y + 3, 10, telemetry::muted, "POS");
                panel.text(48, col_y + 3, 10, telemetry::muted, "CAR (CLICK TO WATCH)");
                panel.right(panel_w - 118, col_y + 3, 10, telemetry::muted, "SPD");
                panel.right(panel_w - 64, col_y + 3, 10, telemetry::muted, "GAP");
                panel.right(panel_w - 12, col_y + 3, 10, telemetry::muted, "STATE");

                // Standings rows
                const float leader_progress = entrants.front().progress;
                const float rows_y          = col_y + col_h;
                for (size_t idx = 0; idx < max_rows; ++idx)
                {
                    const Entrant& e           = entrants[idx];
                    const AiDriverStats& stats = e.ai->GetStats();
                    const bool is_viewed       = e.car == viewed;
                    const float ry             = rows_y + static_cast<float>(idx) * row_h;

                    ImGui::PushID(e.car);
                    ImGui::SetCursorScreenPos(panel.point(6, ry));
                    if (ImGui::Selectable("##entrant", is_viewed, ImGuiSelectableFlags_None, ImVec2((panel_w - 12) * scale, row_h * scale)) && !is_viewed)
                    {
                        chosen = e.car;
                    }

                    char pos_buf[8];
                    snprintf(pos_buf, sizeof(pos_buf), "P%zu", idx + 1);
                    const ImU32 pos_col = idx == 0 ? telemetry::amber : (is_viewed ? telemetry::green : telemetry::ink);
                    panel.text(12, ry + 4, 12, pos_col, pos_buf);

                    const ImU32 swatch = IM_COL32(
                        static_cast<int>(std::clamp(e.paint.r, 0.0f, 1.0f) * 255.0f),
                        static_cast<int>(std::clamp(e.paint.g, 0.0f, 1.0f) * 255.0f),
                        static_cast<int>(std::clamp(e.paint.b, 0.0f, 1.0f) * 255.0f),
                        255);
                    const ImVec2 dot = panel.point(39, ry + row_h * 0.5f);
                    dl->AddCircleFilled(dot, 4.0f * scale, swatch);
                    dl->AddCircle(dot, 4.0f * scale, IM_COL32(230, 240, 248, 160), 12, 1.0f);

                    std::string short_name = e.label;
                    if (short_name.size() > 16)
                    {
                        short_name.resize(15);
                        short_name += ".";
                    }
                    char name_buf[40];
                    snprintf(name_buf, sizeof(name_buf), "%s L%u", short_name.c_str(), stats.lap + 1);
                    panel.text(48, ry + 4, 12, is_viewed ? telemetry::green : IM_COL32(215, 225, 232, 255), name_buf);

                    char spd_buf[16];
                    snprintf(spd_buf, sizeof(spd_buf), "%.0f", std::max(stats.speed_kmh, 0.0f));
                    panel.right(panel_w - 118, ry + 4, 12, telemetry::ink, spd_buf);

                    char gap_buf[20];
                    if (idx == 0)
                    {
                        if (stats.best_lap_time > 0.0f)
                        {
                            snprintf(gap_buf, sizeof(gap_buf), "%.1fs", stats.best_lap_time);
                        }
                        else
                        {
                            snprintf(gap_buf, sizeof(gap_buf), "LEAD");
                        }
                    }
                    else
                    {
                        const float gap_m = std::max(leader_progress - e.progress, 0.0f);
                        const float gap_s = gap_m / std::max(e.speed_ms, 12.0f);
                        snprintf(gap_buf, sizeof(gap_buf), "+%.1fs", gap_s);
                    }
                    panel.right(panel_w - 64, ry + 4, 12, idx == 0 ? telemetry::amber : telemetry::muted, gap_buf);

                    const char* state_txt = "PACE";
                    ImU32 state_col       = IM_COL32(130, 148, 162, 255);
                    if (e.ai->IsHolding())
                    {
                        state_txt = "GRID";
                        state_col = telemetry::amber;
                    }
                    else if (stats.defending)
                    {
                        state_txt = "DEF";
                        state_col = IM_COL32(255, 110, 90, 255);
                    }
                    else if (stats.passing)
                    {
                        state_txt = "PASS";
                        state_col = telemetry::green;
                    }
                    else if (stats.slipstreaming)
                    {
                        state_txt = "DRAFT";
                        state_col = telemetry::cyan;
                    }
                    panel.right(panel_w - 12, ry + 4, 11, state_col, state_txt);

                    ImGui::PopID();
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(3);

        return chosen;
    }

    namespace
    {
        // radians per second, scripts/turntable.lua reads it every frame so any turntable in a showroom follows the panel
        TConsoleVar<float> cvar_turntable_speed("showroom.turntable_speed", 0.175f, "spin rate of showroom turntables in radians per second, negative spins the other way, 0 stops them");
        constexpr float turntable_default_speed = 0.175f;
        float turntable_resume_speed            = turntable_default_speed;

        const ImU32 panel_rule = IM_COL32(53, 73, 90, 180);

        // a flat button in the hud style, cyan outlined while it is the active choice
        bool hud_button(const telemetry::painter& panel, const char* id, float x, float y, float w, float h, const char* label, bool selected, bool enabled = true, float text_size = 12.0f)
        {
            ImGui::SetCursorScreenPos(panel.point(x, y));
            ImGui::BeginDisabled(!enabled);
            const bool pressed = ImGui::InvisibleButton(id, ImVec2(w * panel.scale, h * panel.scale));
            const bool hovered = ImGui::IsItemHovered();
            ImGui::EndDisabled();

            const ImU32 fill = selected ? IM_COL32(83, 216, 229, 60) : (hovered && enabled ? IM_COL32(53, 73, 90, 255) : IM_COL32(43, 58, 72, 230));
            panel.rect(x, y, w, h, fill, 4);
            if (selected)
            {
                panel.dl->AddRect(panel.point(x, y), panel.point(x + w, y + h), telemetry::cyan, 4.0f * panel.scale, 1.5f * panel.scale);
            }

            const ImVec2 size = ImGui::GetFont()->CalcTextSizeA(text_size * panel.scale, FLT_MAX, 0.0f, label);
            const ImU32 ink   = !enabled ? IM_COL32(151, 170, 186, 90) : (selected ? telemetry::ink : IM_COL32(200, 214, 226, 255));
            panel.text(x + (w - size.x / panel.scale) * 0.5f, y + (h - size.y / panel.scale) * 0.5f, text_size, ink, label);
            return pressed && enabled;
        }

        void draw_showroom_controls(Car* car, float panel_x, float panel_y, float scale, const ImVec2& region_pos)
        {
            const float panel_w   = 300;
            const float title_h   = 50;
            const float section_h = 22;
            const float row_h     = 34;
            const float table_y   = title_h;
            const float lamps_y   = table_y + section_h + row_h * 2 + 8;
            const float wheels_y  = lamps_y + section_h + row_h * 2 + 8;
            const float panel_h   = wheels_y + section_h + row_h * 2 + 10;
            const float column_x  = 108;
            const float column_w  = panel_w - column_x - 16;

            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
                ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;
            ImGui::SetNextWindowPos(ImVec2(region_pos.x + panel_x * scale, region_pos.y + panel_y * scale), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(panel_w * scale, panel_h * scale), ImGuiCond_Always);
            if (gui::begin_game_window("##car_showroom_controls", nullptr, flags))
            {
                const telemetry::painter panel{ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), scale, IM_COL32(14, 22, 31, 215)};
                panel.card(0, 0, panel_w, panel_h, "");
                panel.text(16, 10, 20, telemetry::ink, "SHOWROOM");
                panel.right(panel_w - 16, 16, 12, telemetry::cyan, "P TO HIDE");
                panel.line(16, title_h - 6, panel_w - 16, title_h - 6, panel_rule);

                ImGui::PushFont(nullptr, 13 * scale);

                // turntable
                {
                    panel.text(16, table_y + 4, 12, telemetry::muted, "TURNTABLE");
                    const float y = table_y + section_h;
                    panel.text(16, y + 7, 13, telemetry::ink, "Speed");
                    float degrees = cvar_turntable_speed.GetValue() * (180.0f / pi);
                    ImGui::SetCursorScreenPos(panel.point(column_x, y + 2));
                    ImGui::SetNextItemWidth(column_w * scale);
                    if (ImGui::SliderFloat("##turntable_speed", &degrees, -30.0f, 30.0f, "%.1f deg/s", ImGuiSliderFlags_AlwaysClamp))
                    {
                        cvar_turntable_speed.SetValue(degrees * (pi / 180.0f));
                    }
                    hud_tooltip("How fast the turntable spins, negative spins it the other way.");

                    const float speed  = cvar_turntable_speed.GetValue();
                    const bool stopped = speed == 0.0f;
                    const float b_w    = (panel_w - 32 - 12) / 3.0f;
                    const float b_y    = y + row_h;
                    if (hud_button(panel, "##turntable_stop", 16, b_y, b_w, 26, stopped ? "PLAY" : "STOP", stopped))
                    {
                        if (stopped)
                        {
                            cvar_turntable_speed.SetValue(turntable_resume_speed != 0.0f ? turntable_resume_speed : turntable_default_speed);
                        }
                        else
                        {
                            turntable_resume_speed = speed;
                            cvar_turntable_speed.SetValue(0.0f);
                        }
                    }
                    if (hud_button(panel, "##turntable_reverse", 16 + (b_w + 6), b_y, b_w, 26, "REVERSE", false, !stopped))
                    {
                        cvar_turntable_speed.SetValue(-speed);
                    }
                    if (hud_button(panel, "##turntable_default", 16 + (b_w + 6) * 2, b_y, b_w, 26, "DEFAULT", speed == turntable_default_speed))
                    {
                        cvar_turntable_speed.SetValue(turntable_default_speed);
                    }
                }

                // lamps
                {
                    panel.line(16, lamps_y - 4, panel_w - 16, lamps_y - 4, panel_rule);
                    const bool has_lamps = car->HasSwitchableLamps();
                    panel.text(16, lamps_y + 4, 12, telemetry::muted, "LAMPS");
                    if (!has_lamps)
                    {
                        panel.right(panel_w - 16, lamps_y + 5, 11, telemetry::muted, "NO LAMPS ON THIS CAR");
                    }

                    const float y   = lamps_y + section_h;
                    const float b_w = (column_w - 12) / 3.0f;
                    panel.text(16, y + 7, 13, has_lamps ? telemetry::ink : telemetry::muted, "Headlights");
                    const char* beams[] = { "OFF", "LOW", "HIGH" };
                    for (int i = 0; i < 3; i++)
                    {
                        ImGui::PushID(i);
                        if (hud_button(panel, "##beam", column_x + (b_w + 6) * i, y + 2, b_w, 26, beams[i], has_lamps && static_cast<int>(car->GetHeadlights()) == i, has_lamps))
                        {
                            car->SetHeadlights(static_cast<CarHeadlights>(i));
                        }
                        ImGui::PopID();
                    }

                    const float t_y = y + row_h;
                    const float t_w = (column_w - 6) / 2.0f;
                    panel.text(16, t_y + 7, 13, has_lamps ? telemetry::ink : telemetry::muted, "Tail lamps");
                    if (hud_button(panel, "##tail_off", column_x, t_y + 2, t_w, 26, "OFF", has_lamps && !car->GetRearLamps(), has_lamps))
                    {
                        car->SetRearLamps(false);
                    }
                    if (hud_button(panel, "##tail_on", column_x + t_w + 6, t_y + 2, t_w, 26, "ON", has_lamps && car->GetRearLamps(), has_lamps))
                    {
                        car->SetRearLamps(true);
                    }
                }

                // wheels
                {
                    panel.line(16, wheels_y - 4, panel_w - 16, wheels_y - 4, panel_rule);
                    const bool has_wheels = car->IsDrivable();
                    panel.text(16, wheels_y + 4, 12, telemetry::muted, "WHEELS");
                    if (!has_wheels)
                    {
                        panel.right(panel_w - 16, wheels_y + 5, 11, telemetry::muted, "NO STEERING ON THIS CAR");
                    }

                    const float y = wheels_y + section_h;
                    panel.text(16, y + 7, 13, has_wheels ? telemetry::ink : telemetry::muted, "Steering");
                    float steering = car->GetSteeringRequest();
                    ImGui::BeginDisabled(!has_wheels);
                    ImGui::SetCursorScreenPos(panel.point(column_x, y + 2));
                    ImGui::SetNextItemWidth(column_w * scale);
                    if (ImGui::SliderFloat("##steering", &steering, -1.0f, 1.0f, steering < -0.005f ? "%.2f left" : (steering > 0.005f ? "%.2f right" : "centred"), ImGuiSliderFlags_AlwaysClamp))
                    {
                        car->SetSteeringRequest(steering);
                    }
                    hud_tooltip("Turns the front wheels, full travel is the car's steering lock.");
                    ImGui::EndDisabled();

                    const float b_y = y + row_h;
                    const float b_w = (panel_w - 32 - 12) / 3.0f;
                    if (hud_button(panel, "##lock_left", 16, b_y, b_w, 26, "FULL LEFT", has_wheels && steering <= -1.0f, has_wheels))
                    {
                        car->SetSteeringRequest(-1.0f);
                    }
                    if (hud_button(panel, "##lock_centre", 16 + (b_w + 6), b_y, b_w, 26, "CENTRE", has_wheels && steering == 0.0f, has_wheels))
                    {
                        car->SetSteeringRequest(0.0f);
                    }
                    if (hud_button(panel, "##lock_right", 16 + (b_w + 6) * 2, b_y, b_w, 26, "FULL RIGHT", has_wheels && steering >= 1.0f, has_wheels))
                    {
                        car->SetSteeringRequest(1.0f);
                    }
                }

                ImGui::PopFont();
            }
            ImGui::End();
        }
    }

    void draw_showroom_panel(Car* car, bool collapsed)
    {
        if (!car || !ImGui::GetCurrentContext())
        {
            return;
        }

        ImVec2 region_pos;
        ImVec2 region_size;
        float scale = 1.0f;
        if (!hud_region(region_pos, region_size, scale))
        {
            return;
        }

        using namespace car_paints;
        const int family_count = static_cast<int>(family::count);
        const float margin     = 24;
        const float panel_w    = 372;
        const float title_h    = 50;
        const float row_h      = 40;
        const float chip_x     = 112;
        const float chip_d     = 30;
        const float chip_step  = 36;
        const float info_h     = 66;
        const int   finish_columns = 3;
        const float finish_title   = 30;
        const float finish_step    = 30;
        const int   finish_rows    = (finish_count + finish_columns - 1) / finish_columns;
        const float lab_title  = 34;
        const float slider_h   = 30;
        const int   lab_rows   = 5;
        const float rows_y     = title_h;
        const float info_y     = rows_y + row_h * family_count + 4;
        const float finish_y   = info_y + info_h;
        const float lab_y      = finish_y + finish_title + finish_step * finish_rows + 6;
        const float panel_h    = collapsed ? 40 : lab_y + lab_title + slider_h * lab_rows + 14;
        const float panel_x    = margin;
        // the editor keeps its viewport buttons in the top left corner
        const float panel_y    = Engine::IsFlagSet(EngineMode::EditorVisible) ? 52.0f : 8.0f;
        const int   selected   = car->GetPaintIndex();
        const int   selected_finish = car->GetPaintFinish();
        Material* material     = car->GetPaintMaterial();

        auto swatch = [](uint8_t r, uint8_t g, uint8_t b, int alpha = 255)
        {
            return IM_COL32(r, g, b, alpha);
        };

        // a chip hints at the finish: gloss gets a sharp highlight, metallic a soft sheen, matte none, iridescent a hue ring
        auto draw_chip = [&](ImDrawList* dl, ImVec2 center, float radius, const paint& p, bool is_selected, bool hovered)
        {
            const ImU32 base = swatch(p.r, p.g, p.b);
            if (is_selected || hovered)
            {
                dl->AddCircle(center, radius + 3.5f * scale, is_selected ? telemetry::ink : IM_COL32(151, 170, 186, 160), 32, (is_selected ? 2.0f : 1.0f) * scale);
            }
            dl->AddCircleFilled(center, radius, base, 32);

            const bool matte = p.preset == MaterialPaintPreset::Matte || p.preset == MaterialPaintPreset::Satin;
            if (!matte)
            {
                const bool metallic = p.preset == MaterialPaintPreset::Metallic || p.preset == MaterialPaintPreset::Pearl || p.preset == MaterialPaintPreset::Candy;
                const ImU32 sheen   = lerp_color(base, IM_COL32(255, 255, 255, 255), metallic ? 0.35f : 0.15f);
                dl->AddCircleFilled(ImVec2(center.x - radius * 0.22f, center.y - radius * 0.22f), radius * 0.62f, with_alpha(sheen, metallic ? 150 : 90), 24);
                dl->AddCircleFilled(ImVec2(center.x - radius * 0.38f, center.y - radius * 0.4f), radius * 0.2f, IM_COL32(255, 255, 255, metallic ? 120 : 190), 16);
            }

            if (p.pr || p.pg || p.pb)
            {
                dl->AddCircle(center, radius - 1.5f * scale, swatch(p.pr, p.pg, p.pb, 140), 32, 1.5f * scale);
            }

            if (p.iridescence > 0.0f)
            {
                const int segments  = 24;
                const float time    = static_cast<float>(ImGui::GetTime());
                const float thick   = 2.5f * scale;
                for (int s = 0; s < segments; s++)
                {
                    const float a0 = (s / static_cast<float>(segments)) * 2.0f * pi;
                    const float a1 = ((s + 1) / static_cast<float>(segments)) * 2.0f * pi;
                    float r, g, b;
                    ImGui::ColorConvertHSVtoRGB(std::fmod(s / static_cast<float>(segments) + time * 0.08f, 1.0f), 0.65f, 1.0f, r, g, b);
                    dl->PathArcTo(center, radius - thick * 0.5f, a0, a1 + 0.02f, 4);
                    dl->PathStroke(ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, 0.85f)), thick);
                }
            }

            dl->AddCircle(center, radius, IM_COL32(0, 0, 0, 90), 32, 1.0f * scale);
        };

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 3.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6 * scale, 4 * scale));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(43 / 255.0f, 58 / 255.0f, 72 / 255.0f, 0.9f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(53 / 255.0f, 73 / 255.0f, 90 / 255.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(53 / 255.0f, 73 / 255.0f, 90 / 255.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.9f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(126 / 255.0f, 236 / 255.0f, 245 / 255.0f, 1.0f));
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;

        ImGui::SetNextWindowPos(ImVec2(region_pos.x + panel_x * scale, region_pos.y + panel_y * scale), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(panel_w * scale, panel_h * scale), ImGuiCond_Always);
        if (gui::begin_game_window("##car_paint_picker", nullptr, flags))
        {
            const telemetry::painter panel{ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), scale, IM_COL32(14, 22, 31, 215)};
            ImDrawList* dl = ImGui::GetWindowDrawList();

            if (collapsed)
            {
                panel.card(0, 0, panel_w, panel_h, "");
                panel.text(16, 12, 14, telemetry::ink, "SHOWROOM");
                const char* name = selected >= 0 ? palette[selected].name : "Factory paint";
                panel.text(112, 13, 13, telemetry::muted, name);
                panel.right(panel_w - 16, 13, 12, telemetry::cyan, "P TO OPEN");
            }
            else
            {
                panel.card(0, 0, panel_w, panel_h, "");
                panel.text(16, 10, 20, telemetry::ink, "PAINT");
                panel.right(panel_w - 16, 16, 12, telemetry::cyan, "P TO HIDE");
                panel.line(16, title_h - 6, panel_w - 16, title_h - 6, panel_rule);

                // one row per colour family, chips in palette order
                int hovered_index = -1;
                for (int f = 0; f < family_count; f++)
                {
                    const float y = rows_y + row_h * f;
                    panel.text(16, y + 13, 12, telemetry::muted, family_name(static_cast<family>(f)));

                    int column = 0;
                    for (int i = 0; i < palette_count; i++)
                    {
                        if (static_cast<int>(palette[i].group) != f)
                        {
                            continue;
                        }

                        const float x       = chip_x + chip_step * column;
                        const ImVec2 min    = panel.point(x, y + (row_h - chip_d) * 0.5f);
                        const ImVec2 center = ImVec2(min.x + chip_d * 0.5f * scale, min.y + chip_d * 0.5f * scale);
                        ImGui::PushID(i);
                        ImGui::SetCursorScreenPos(min);
                        if (ImGui::InvisibleButton("##paint", ImVec2(chip_d * scale, chip_d * scale)))
                        {
                            car->SetPaint(i);
                        }
                        const bool hovered = ImGui::IsItemHovered();
                        if (hovered)
                        {
                            hovered_index = i;
                        }
                        ImGui::PopID();

                        draw_chip(dl, center, chip_d * 0.5f * scale, palette[i], i == selected, hovered);
                        column++;
                    }
                }

                // the hovered paint previews its name, otherwise the applied one, a finish other than the original names itself
                const int shown = hovered_index >= 0 ? hovered_index : selected;
                panel.line(16, info_y, panel_w - 16, info_y, panel_rule);
                if (shown >= 0)
                {
                    const paint& p           = palette[shown];
                    const char* finish_label = selected_finish > 0 ? finishes[selected_finish].name : p.finish;
                    panel.rect(16, info_y + 12, 6, 42, swatch(p.r, p.g, p.b), 3);
                    panel.text(32, info_y + 10, 20, telemetry::ink, p.name);
                    if (p.code[0] != '\0')
                    {
                        panel.label(32, info_y + 36, 13, telemetry::amber, "%s  /  %s", p.code, finish_label);
                    }
                    else
                    {
                        panel.text(32, info_y + 36, 13, telemetry::amber, finish_label);
                    }
                    panel.right(panel_w - 16, info_y + 39, 11, telemetry::muted, hovered_index >= 0 && hovered_index != selected ? "CLICK TO APPLY" : "APPLIED");
                }
                else
                {
                    panel.text(32, info_y + 10, 20, telemetry::ink, "Factory paint");
                    panel.text(32, info_y + 36, 13, telemetry::muted, selected_finish > 0 ? finishes[selected_finish].name : "Pick a colour to repaint the car");
                }

                // any colour takes any finish
                panel.line(16, finish_y, panel_w - 16, finish_y, panel_rule);
                panel.text(16, finish_y + 9, 13, telemetry::muted, "FINISH");
                panel.right(panel_w - 16, finish_y + 10, 11, telemetry::muted, "ANY COLOUR, ANY FINISH");
                {
                    const float b_w = (panel_w - 32 - 6.0f * (finish_columns - 1)) / finish_columns;
                    for (int i = 0; i < finish_count; i++)
                    {
                        const int column = i % finish_columns;
                        const int row    = i / finish_columns;
                        ImGui::PushID(i);
                        if (hud_button(panel, "##finish", 16 + (b_w + 6) * column, finish_y + finish_title + finish_step * row, b_w, 26, finishes[i].name, i == selected_finish, true, 11.0f))
                        {
                            car->SetPaintFinish(i);
                        }
                        hud_tooltip(finishes[i].description);
                        ImGui::PopID();
                    }
                }

                // live finish controls on the painted panels, picking a colour or a finish resets them
                panel.line(16, lab_y, panel_w - 16, lab_y, panel_rule);
                panel.text(16, lab_y + 10, 13, telemetry::muted, "FINE TUNING");
                panel.right(panel_w - 16, lab_y + 11, 11, telemetry::muted, "SWATCHES ARE APPROXIMATE");
                if (material)
                {
                    struct lab_slider
                    {
                        const char* label;
                        const char* tooltip;
                        MaterialProperty property;
                        float min;
                        float max;
                        const char* format;
                    };
                    const lab_slider sliders[lab_rows] =
                    {
                        { "Flakes",         "Aluminium platelets under the coat that sparkle as the view moves.",                    MaterialProperty::FlakeStrength,        0.0f,   1.0f,    "%.2f"  },
                        { "Pearl",          "Mica pearl that shifts the colour toward the pearl tint at glancing angles.",          MaterialProperty::PearlStrength,        0.0f,   1.0f,    "%.2f"  },
                        { "Coat roughness", "Roughness of the clear coat, low is a wet mirror, high is satin.",                     MaterialProperty::Clearcoat_Roughness,  0.0f,   0.6f,    "%.3f"  },
                        { "Iridescence",    "Thin film interference: the colour shifts through hues with the viewing angle.",       MaterialProperty::Iridescence,          0.0f,   1.0f,    "%.2f"  },
                        { "Film thickness", "Thickness of the interference film, it picks which hues the paint travels through.", MaterialProperty::IridescenceThickness, 100.0f, 1200.0f, "%.0f nm" },
                    };

                    ImGui::PushFont(nullptr, 13 * scale);
                    for (int s = 0; s < lab_rows; s++)
                    {
                        const lab_slider& slider = sliders[s];
                        const float y            = lab_y + lab_title + slider_h * s;
                        const bool disabled      = slider.property == MaterialProperty::IridescenceThickness && material->GetProperty(MaterialProperty::Iridescence) <= 0.0f;
                        panel.text(16, y + 6, 13, disabled ? IM_COL32(151, 170, 186, 110) : telemetry::ink, slider.label);

                        ImGui::PushID(s);
                        ImGui::BeginDisabled(disabled);
                        ImGui::SetCursorScreenPos(panel.point(136, y + 1));
                        ImGui::SetNextItemWidth((panel_w - 136 - 16) * scale);
                        float value = material->GetProperty(slider.property);
                        if (ImGui::SliderFloat("##lab", &value, slider.min, slider.max, slider.format, ImGuiSliderFlags_AlwaysClamp))
                        {
                            car->SetPaintProperty(slider.property, value);
                        }
                        hud_tooltip(slider.tooltip);
                        ImGui::EndDisabled();
                        ImGui::PopID();
                    }
                    ImGui::PopFont();
                }
            }
        }
        ImGui::End();

        // the stage controls sit in the opposite corner so the car stays framed between the two
        if (!collapsed)
        {
            draw_showroom_controls(car, region_size.x / scale - margin - 300.0f, panel_y, scale, region_pos);
        }

        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(6);
    }

    int draw_service_menu(const service_menu& menu)
    {
        ImVec2 region_pos;
        ImVec2 region_size;
        float scale = 1.0f;
        if (!hud_region(region_pos, region_size, scale) || menu.row_count == 0)
        {
            return -1;
        }

        // centred above the cockpit overlay so the car stays in view behind it
        const float width    = region_size.x / scale;
        const float height   = region_size.y / scale;
        const float panel_w  = 440;
        const float title_h  = 44;
        const float row_h    = 34;
        const float footer_h = 46;
        const float panel_h  = title_h + row_h * menu.row_count + footer_h;
        const float panel_x  = (width - panel_w) * 0.5f;
        const float panel_y  = height * 0.52f;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.22f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.32f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(83 / 255.0f, 216 / 255.0f, 229 / 255.0f, 0.45f));
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;

        int chosen = -1;
        ImGui::SetNextWindowPos(ImVec2(region_pos.x + panel_x * scale, region_pos.y + panel_y * scale), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(panel_w * scale, panel_h * scale), ImGuiCond_Always);
        if (gui::begin_game_window("##car_service_menu", nullptr, flags))
        {
            const telemetry::painter panel{ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), scale, IM_COL32(14, 22, 31, 215)};
            panel.card(0, 0, panel_w, panel_h, "");
            panel.text(16, 10, 20, telemetry::ink, menu.shop);
            panel.right(panel_w - 16, 15, 12, telemetry::cyan, "SERVICES");
            panel.line(16, title_h - 4, panel_w - 16, title_h - 4, IM_COL32(53, 73, 90, 180));

            ImGui::PushFont(nullptr, 16 * scale);
            for (uint32_t i = 0; i < menu.row_count; ++i)
            {
                const service_row& row = menu.rows[i];
                const float y          = title_h + row_h * i;
                ImGui::PushID(static_cast<int>(i));
                ImGui::SetCursorScreenPos(panel.point(8, y + 2));
                ImGui::BeginDisabled(!row.enabled);
                if (ImGui::Selectable("##service", false, ImGuiSelectableFlags_None, ImVec2((panel_w - 16) * scale, (row_h - 4) * scale)))
                {
                    chosen = static_cast<int>(i);
                }
                ImGui::EndDisabled();
                panel.text(18, y + 8, 16, row.enabled ? telemetry::ink : telemetry::muted, row.name);
                panel.right(panel_w - 18, y + 10, 13, telemetry::amber, row.detail);
                ImGui::PopID();
            }
            ImGui::PopFont();

            const float footer_y = title_h + row_h * menu.row_count + 6;
            if (menu.progress >= 0.0f)
            {
                panel.bar(16, footer_y + 4, panel_w - 32, 8, menu.progress, telemetry::cyan);
                panel.text(16, footer_y + 18, 12, telemetry::cyan, menu.status);
            }
            else
            {
                panel.text(16, footer_y + 10, 13, telemetry::green, menu.status);
            }
        }
        ImGui::End();
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar(3);

        return chosen;
    }
    static void draw_simulated_systems(Physics* physics)
    {
        if (!physics) return;
        auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
        if (!simulation) return;
        auto& s = *simulation;
        const auto& p = s.get_spec();
        const auto& rotations = s.get_visual_rotations();
        const bool full = CarPhysics::Get(*physics).GetVehicleSimMode() == VehicleSimMode::Full;
        ImGui::TextWrapped(!p.packaging.authored ? "Using the generic powertrain layout." : p.packaging.estimated ?
            "Powertrain placement is estimated for this car." : "Powertrain placement uses the car's measured layout.");
        if (!full)
            ImGui::TextWrapped("Select Full physics in Setup to run the engine and suspension.");
        if (ImGui::CollapsingHeader("Engine and combustion", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (full)
                ImGui::Text("%s   %.0f RPM   Mean %.1f Nm", s.get_engine_running() ? "RUNNING" : "STOPPED", s.get_current_engine_rpm(), s.get_engine_output_torque());
            if (p.engine_rotary)
            {
                ImGui::TextWrapped("Rotary engine. The cutaway shows the housing and output shaft. Rotor motion is not simulated.");
            }
            else
            {
                const auto& engine = s.get_engine_dynamics();
                ImGui::Text("%d cylinders / %d banks / %.2f litres", engine.count, engine.banks, p.engine_displacement_l);
                ImGui::Text("Bore %.1f mm   Stroke %.1f mm", engine.bore * 1000, engine.stroke * 1000);
                ImGui::Text("Rod length %.1f mm", engine.rod_length * 1000);
                ImGui::Text("Piston %.0f g    Rod %.0f g", engine.piston_mass * 1000, engine.rod_mass * 1000);
                if (!p.engine_rod_length_mm || !p.engine_piston_mass || !p.engine_rod_mass)
                    ImGui::TextDisabled("Missing rod or piston data is estimated.");
                if (full)
                {
                    ImGui::Text("Crank %.1f deg / 720", rotations.combustion_cycle * 180.0f / pi);
                    if (!s.is_parked() || s.dyno.mounted)
                    {
                        ImGui::Text("Gas torque %.1f Nm", s.get_cylinder_torque());
                        ImGui::Text("Highest cylinder pressure %.1f bar", s.get_cylinder_pressure() * 1.e-5f);
                        ImGui::Text("Total piston side load %.0f N", s.get_piston_side_load());
                        ImGui::Text("Ring and skirt friction %.2f Nm", s.get_piston_friction_torque());
                        ImGui::TextWrapped("Pistons and rods follow the crank model. Valve motion is illustrative.");
                    }
                    else
                        ImGui::TextDisabled("Parked. Cylinder forces are off.");
                }
            }
            if (full)
            {
                ImGui::Text("Starter %s   Intake %s", s.get_starter_engaged() ? "engaged" : "off", s.get_intake_flooded() ? "FLOODED" : "clear");
                ImGui::Text("Limiter %s", s.get_rev_limiter_active() ? "FUEL CUT" : "off");
            }
        }
        const auto& assembly = s.get_multibody_state();
        if (full && assembly.engine_block && !s.dyno.mounted && ImGui::CollapsingHeader("Engine mounts"))
        {
            std::lock_guard<std::recursive_mutex> lock(PhysicsWorld::GetMutex());
            ImGui::Text("Engine mass %.1f kg%s", assembly.engine_block->getMass(), p.engine_block_mass ? "" : " (estimated)");
            ImGui::TextWrapped("Mount travel is the distance between the chassis and block anchors. Force includes static load.");
            int index = 0;
            for (const auto* joint : assembly.engine_mounts)
            {
                ++index;
                physx::PxTransform chassis, block;
                if (!::car::joint_world_frames(joint, chassis, block)) continue;
                const auto* constraint = joint->getConstraint();
                if (!constraint || !constraint->getScene()) continue;
                physx::PxVec3 force, moment;
                constraint->getForce(force, moment);
                ImGui::Text("Mount %d     %.3f mm     %.0f N", index, (chassis.p - block.p).magnitude() * 1000, force.magnitude());
            }
        }
        if (ImGui::CollapsingHeader("Clutch, gearbox and driveshaft", ImGuiTreeNodeFlags_DefaultOpen))
        {
            const int gear = std::clamp(s.get_current_gear(), 0, p.gear_count - 1);
            const float input_rpm = s.get_gearbox_input_angular_velocity() * 60.0f / (2*pi);
            ImGui::Text("Gear: %s   Ratio: %.3f   Final: %.3f   Overall: %.3f", s.get_gear_string(), p.gear_ratios[gear], p.pinion_ratio(gear), p.overall_ratio(gear));
            ImGui::Text("Clutch: %.0f%%   Slip: %.0f RPM", s.get_clutch()*100, s.get_current_engine_rpm()-input_rpm);
            ImGui::Text("Gearbox input: %.0f RPM   %s", input_rpm, s.get_is_shifting() ? "SHIFTING" : "engaged");
            ImGui::Text("Shaft: %.1f Nm   Twist: %.4f rad", s.get_driveshaft_torque(), s.get_driveshaft_twist());
            const int drive = s.active_drivetrain();
            ImGui::Text("Differential: %s   %s", p.rear_spool ? "Rear spool" : s.get_diff_type_name(), drive == 0 ? "RWD" : drive == 1 ? "FWD" : "AWD");
            if (drive == 2) ImGui::Text("Front torque split: %.0f%%", p.torque_split_front*100);
            ImGui::TextDisabled("Selected gear pair is highlighted in orange.");
        }
        if (ImGui::CollapsingHeader("Electric motor and energy storage", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (!p.electric_enabled) ImGui::TextDisabled("Not enabled on this car.");
            else
            {
                const auto& battery = s.get_hybrid_state();
                const float soc = battery.energy_j / std::max(p.battery_capacity_kwh * 3600000.0f, 1.0f);
                ImGui::Text("Motor: %.1f Nm   %.1f kW", s.get_motor_torque(), s.get_motor_power_kw());
                ImGui::Text("%s   %d pole pairs", battery.electrical_power_w < 0 ? "REGENERATING" : battery.electrical_power_w > 0 ? "MOTORING" : "IDLE", p.electric_motor_pole_pairs);
                ImGui::ProgressBar(std::clamp(soc,0.0f,1.0f), ImVec2(-1,0), "Battery state of charge");
                ImGui::Text("%.3f / %.3f kWh   %.1f C", battery.energy_j/3600000.0f, p.battery_capacity_kwh, battery.temperature);
                ImGui::Text("Electrical: %.1f kW   Loss: %.0f W", battery.electrical_power_w/1000, battery.loss_power_w);
                ImGui::Text("Thermal derating: %.0f%%", (1-std::clamp((p.battery_cutoff_temp-battery.temperature)/std::max(p.battery_cutoff_temp-p.battery_derate_temp,1.0f),0.0f,1.0f))*100);
            }
        }
        if (ImGui::CollapsingHeader("Boost and driver assists"))
        {
            ImGui::Text("Engine drag %.1f Nm   Pumping %.1f Nm   Firing demand %.0f%%",
                s.get_engine_drag_torque(), s.get_engine_pumping_torque(), 100.0f * s.get_exhaust_load());
            ImGui::Text("Boost: %s   %.2f / %.2f bar", s.get_turbo_enabled() ? "enabled" : "not fitted", s.get_boost_pressure(), p.boost_max_pressure);
            const auto aid = [](const char* label, int level, bool active)
            {
                if (active) ImGui::PushStyleColor(ImGuiCol_Text, telemetry::green);
                if (level) ImGui::Text("%s  %d / 5  %s", label, level, active ? "ACTIVE" : "idle");
                else ImGui::Text("%s  Off", label);
                if (active) ImGui::PopStyleColor();
            };
            aid("ABS", s.get_abs_level(), s.is_abs_active_any());
            aid("Traction", s.get_tc_level(), s.is_tc_active());
            aid("Stability", s.get_stability_level(), s.get_assist_state().stability_active);
            aid("Steering", s.get_steering_level(), s.is_steering_assist_active());
            ImGui::Text("Throttle %.0f%%   Brake %.0f%%   Steering %.2f", s.get_throttle()*100, s.get_brake()*100, s.get_steering());
            ImGui::Text("Column twist %.2f deg   Handwheel %.1f Nm", s.get_column_twist() * 180.0f / 3.14159265f,
                s.get_handwheel_torque(::car::Simulation::handwheel_lock_rad));
        }
        if (ImGui::CollapsingHeader("Tires, suspension and brake thermals"))
        {
            for (int i = 0; i < 4; ++i)
            {
                const auto& w = s.get_wheel_state(i);
                ImGui::Text("%s: %.0f N   %.2f bar   radius %.3f m", car::wheel_names[i], w.tire_load, w.pressure_bar, w.effective_radius);
                ImGui::Text("  Tire %.0f C / core %.0f C / wear %.1f%%", w.thermal.avg_surface(), w.thermal.core, w.wear*100);
                ImGui::Text("  Brake %.0f C / %.0f%%   Slip %.3f", s.get_wheel_brake_temp(i), s.get_wheel_brake_efficiency(i)*100, w.slip_ratio);
                ImGui::Text("  Spring %.0f N / drive %.0f Nm", s.get_wheel_suspension_force(i), w.drive_torque);
            }
        }
        if (ImGui::CollapsingHeader("Aerodynamics and ground effect"))
        {
            const auto& a = s.get_aero_debug();
            ImGui::Text("Drag %.0f N   Side %.0f N", a.drag_force.magnitude(), a.side_force.magnitude());
            ImGui::Text("Downforce front %.0f / rear %.0f N", a.front_downforce_n, a.rear_downforce_n);
            ImGui::Text("Ride height %.3f m   Ground factor %.2f", a.ride_height, a.ground_effect_factor);
            ImGui::Text("DRS: %s", s.get_drs_active() ? "OPEN" : "closed");
        }
    }
}
