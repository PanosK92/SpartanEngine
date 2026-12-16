/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ======================
#include "pch.h"
#include "CarRain.h"
#include "Car.h"
#include "../world/Entity.h"
#include "../world/components/Render.h"
#include "../geometry/Mesh.h"
#include "../math/Vector2.h"
#include "../core/ThreadPool.h"
#include "../profiling/Profiler.h"
#include <array>
#include <vector>
#include <cfloat>
#include <algorithm>
#include <functional>
//=================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
using namespace spartan::water_drops;
//============================

namespace spartan
{
    namespace
    {
        // waxed paint and glass
        constexpr float hysteresis_dry   = 0.25f;  // cosine of the receding minus the advancing contact angle
        constexpr float hysteresis_wet   = 0.08f;  // over paint that is already wet the contact line hardly snags
        constexpr float snag_pinning     = 1.0f;   // dirt and cut paint wet out instead of beading, the contact line catches on them
        constexpr float wake_shelter     = 0.25f;  // faces looking downstream sit in separated, slow air
        constexpr float residue_depth    = 5.0e-6f; // metres of water a sliding drop leaves on the paint it wets

        // rain
        constexpr uint32_t rain_samples    = 4096;   // texels the rain is evaluated on per step, each stands for its share of the paint

        // drops
        constexpr float drop_mass_min      = 5.0e-8f; // kg, 0.05 mg, anything lighter is micro water
        constexpr float drop_mass_nucleate = 7.0e-7f; // kg, this much micro water on one texel has coalesced into a drop
        constexpr float micro_life         = 900.0f;  // seconds on the evaporation clock the micro water of a texel lasts
        constexpr float micro_radius       = 1.5e-4f; // metres, a typical micro droplet, sets how much faster it dries in the airflow
        constexpr float transfer_tolerance = 0.015f;  // metres a point may sit off the map it walks onto
        constexpr float step_texels        = 0.5f;    // longest move per substep
        constexpr uint32_t steps_max       = 24;
        constexpr uint32_t merges_max      = 4;
        constexpr float step_max           = 1.0f / 30.0f;
        constexpr float prewarm_seconds    = 20.0f;
        constexpr float prewarm_step       = 0.05f;

        // atlas
        constexpr float surface_none   = 1.0e30f;
        constexpr float texel_size_min = 0.004f;
        constexpr uint32_t texels_cap  = 4000000;
        constexpr uint32_t atlas_max   = 4096;

        // shape, what the dirt reads to know where the body shelters it and where the air and rain get at it
        constexpr float shelter_reach     = 0.3f;   // metres the horizon is searched for body that closes over a texel
        constexpr float convexity_reach   = 0.03f;  // metres, the scale an edge or a crease and the local slope are measured at
        constexpr float facet_bend        = 0.03f;  // bend a tessellated panel shows at its triangle edges, ignored
        constexpr uint32_t shelter_steps  = 10;
        constexpr uint32_t shelter_axes   = 6;      // each walked both ways

        enum : uint8_t
        {
            kind_empty = 0, // no paint
            kind_face  = 1, // paint facing along this map's axis and side
            kind_other = 2  // paint that belongs to another map, a drop walking onto it changes map
        };

        enum : uint8_t
        {
            state_held       = 0,
            state_detached   = 1,
            state_evaporated = 2
        };

        struct face_rect
        {
            uint32_t x = 0;
            uint32_t y = 0;
            uint32_t w = 0;
            uint32_t h = 0;
        };

        struct drop
        {
            Vector3 position = Vector3::Zero; // car local, on the paint
            Vector3 velocity = Vector3::Zero; // car local, along the paint, m/s
            Vector3 normal   = Vector3::Up;   // car local, of the paint under it
            Vector3 lean     = Vector3::Zero; // force along the paint over the pinning force
            float mass       = 0.0f;          // kg, 0 for a free slot
            float seed       = 0.0f;
            uint32_t texel   = 0;
            uint8_t face     = 0;
            uint8_t state    = state_held;
        };

        // atlas
        Entity* baked_root         = nullptr;
        uint64_t atlas_body_id     = 0;
        uint64_t prepared_root_id  = 0;
        uint32_t state_version     = 0;
        uint32_t atlas_w           = 0;
        uint32_t atlas_h           = 0;
        float texel_size           = texel_size_min;
        Vector3 box_min            = Vector3::Zero;
        Vector3 box_max            = Vector3::Zero;
        array<face_rect, 6> faces  = {};
        vector<float> surface;        // the gpu copy, axis coordinate where the texel belongs to its own map
        vector<float> height;         // axis coordinate of the outermost paint, whichever map it belongs to
        vector<uint32_t> texel_info;  // packed normal (3 x snorm8) and kind
        vector<uint32_t> face_texels; // every texel of paint that belongs to its map, where rain can land
        vector<uint8_t> shelter;      // how much the body closes over the texel, 0 open sky to 255 deep in a crevice
        vector<uint8_t> convexity;    // how sharp an outer edge the texel sits on, 0 flat or hollow to 255 a knife edge
        vector<uint8_t> snag;         // what the dirt and the paint damage add to the pinning, 0 clean clearcoat to 255 caked or cut
        vector<float> micro;          // milligrams or a negative packed trail, and evaporation clock stamp
        vector<int32_t> occupant;     // the drop whose centre sits on the texel
        vector<int32_t> pending_slot; // where the texel's change waits in texels_pending

        // simulation
        vector<drop> drops;
        vector<uint32_t> drops_free;
        vector<CarRainDropGpu> drops_gpu;
        vector<CarRainTexelGpu> texels_pending;
        vector<CarRainTexelGpu> texels_frame;
        vector<CarRain::Wash> washes;
        float clock        = 10000.0f; // a texel stamped at 0 has long dried
        float humidity     = humidity_dry;
        bool active        = false;
        uint32_t rng_state = 0x9e3779b9u;

        // the moves run tile by tile on every thread, the atlas is cut into square tiles in four colours, a drop is moved by
        // the thread of the tile it starts the step in and may run a margin past it, past that it waits for the serial pass,
        // so everything a move touches lies within the margin plus the reach of a merge, and tiles of one colour sit a whole
        // tile apart, far beyond that
        constexpr uint32_t tile_size   = 32;
        constexpr int32_t tile_margin  = 10; // plus 3 texels of merge reach and 1 of sweep, twice that must stay within a tile

        struct move_resume
        {
            uint32_t drop  = 0;
            uint32_t first = 0; // the substep it continues from
            uint32_t steps = 0;
            float speed    = 0.0f;
            float step     = 0.0f;
        };

        // what the moves of one tile leave behind, merged in tile order once every tile of a colour is done
        struct move_context
        {
            int32_t x_min = 0;
            int32_t y_min = 0;
            int32_t x_max = 0;
            int32_t y_max = 0;
            vector<CarRain::Wash> washes;
            vector<uint32_t> fresh; // texels whose micro water changed and that were not waiting for the gpu yet
            uint32_t pending_base = 0;
            vector<uint32_t> freed;
            vector<move_resume> resumes;

            bool holds(uint32_t texel) const
            {
                const int32_t x = static_cast<int32_t>(texel % atlas_w);
                const int32_t y = static_cast<int32_t>(texel / atlas_w);
                return x >= x_min && x <= x_max && y >= y_min && y <= y_max;
            }
        };
        thread_local move_context* context = nullptr;

        uint32_t tiles_x = 0;
        uint32_t tiles_y = 0;
        array<uint32_t, 5> colour_first = {}; // the ranked tiles of each colour
        vector<uint32_t> tile_rank;           // tiles ordered colour by colour
        vector<uint32_t> tile_order;          // the tile at each rank
        vector<uint32_t> tile_first;          // where the drops of each ranked tile start in tile_drops
        vector<uint32_t> tile_cursor;
        vector<uint32_t> tile_drops;
        vector<uint32_t> tiles_busy;
        vector<move_context> contexts;
        vector<move_resume> resumes;

        // rain samples, drawn on every thread and landed in order
        struct rain_sample
        {
            uint32_t texel = 0;
            uint32_t count = 0;
            uint8_t face   = 0;
        };
        vector<rain_sample> rain_hits;

        float random01()
        {
            rng_state ^= rng_state << 13;
            rng_state ^= rng_state >> 17;
            rng_state ^= rng_state << 5;
            return static_cast<float>(rng_state >> 8) / 16777216.0f;
        }

        void wash(CarRain::WashKind kind, uint32_t drop_index, uint32_t texel, uint32_t other = 0)
        {
            CarRain::Wash w;
            w.kind  = kind;
            w.drop  = drop_index;
            w.texel = texel;
            w.other = other;
            (context ? context->washes : washes).push_back(w);
        }

        uint32_t hash(uint32_t x, uint32_t y)
        {
            uint32_t h = x * 1664525u + y * 22695477u + 1013904223u;
            h ^= h >> 16;
            h *= 0x7feb352du;
            h ^= h >> 15;
            h *= 0x846ca68bu;
            h ^= h >> 16;
            return h;
        }

        float get(const Vector3& v, uint32_t axis)
        {
            return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
        }

        void set(Vector3& v, uint32_t axis, float value)
        {
            (axis == 0 ? v.x : (axis == 1 ? v.y : v.z)) = value;
        }

        // the two axes a map spans, the same pairs as rain_plane() in common_rain.hlsl
        uint32_t axis_u(uint32_t axis) { return axis == 0 ? 1 : 0; }
        uint32_t axis_v(uint32_t axis) { return axis == 2 ? 1 : 2; }

        uint32_t pack_info(const Vector3& n, uint8_t kind)
        {
            auto q = [](float x)
            {
                return static_cast<uint32_t>(static_cast<int32_t>(roundf(clamp(x, -1.0f, 1.0f) * 127.0f)) & 0xff);
            };
            return q(n.x) | (q(n.y) << 8) | (q(n.z) << 16) | (static_cast<uint32_t>(kind) << 24);
        }

        Vector3 info_normal(uint32_t info)
        {
            auto d = [](uint32_t b)
            {
                return static_cast<float>(static_cast<int8_t>(b & 0xff)) / 127.0f;
            };
            return Vector3(d(info), d(info >> 8), d(info >> 16)).Normalized();
        }

        uint8_t info_kind(uint32_t info)
        {
            return static_cast<uint8_t>(info >> 24);
        }

        uint8_t face_of(const Vector3& n)
        {
            const float ax = fabsf(n.x);
            const float ay = fabsf(n.y);
            const float az = fabsf(n.z);
            const uint32_t axis = ax > ay ? (ax > az ? 0 : 2) : (ay > az ? 1 : 2);
            return static_cast<uint8_t>(axis * 2 + (get(n, axis) < 0.0f ? 1 : 0));
        }

        uint8_t face_at(uint32_t texel)
        {
            const uint32_t x = texel % atlas_w;
            const uint32_t y = texel / atlas_w;
            for (uint8_t f = 0; f < 6; f++)
            {
                const face_rect& r = faces[f];
                if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
                    return f;
            }
            return 0;
        }

        bool locate(uint32_t face, const Vector3& p, uint32_t& texel, Vector2* offset = nullptr)
        {
            const uint32_t axis = face / 2;
            const uint32_t u    = axis_u(axis);
            const uint32_t v    = axis_v(axis);
            const face_rect& r  = faces[face];
            const float fu      = (get(p, u) - get(box_min, u)) / texel_size + 1.0f;
            const float fv      = (get(p, v) - get(box_min, v)) / texel_size + 1.0f;
            if (fu < 0.0f || fv < 0.0f || fu >= static_cast<float>(r.w) || fv >= static_cast<float>(r.h))
                return false;

            const uint32_t x = static_cast<uint32_t>(fu);
            const uint32_t y = static_cast<uint32_t>(fv);
            texel = (r.y + y) * atlas_w + r.x + x;
            if (offset)
            {
                *offset = Vector2(fu - static_cast<float>(x) - 0.5f, fv - static_cast<float>(y) - 0.5f);
            }
            return true;
        }

        // The atlas stores depth at the centre. Reconstruct the local tangent plane so two
        // drops straddling a texel edge on sloping glass meet at their true separation.
        float texel_depth(uint32_t texel, uint32_t axis, const Vector3& n, const Vector2& offset)
        {
            const float nd = get(n, axis);
            // Only a transfer to another map can see the surface almost edge on.
            if (fabsf(nd) < 0.25f)
                return height[texel];

            return height[texel] - texel_size * (get(n, axis_u(axis)) * offset.x + get(n, axis_v(axis)) * offset.y) / nd;
        }

        Vector3 texel_position(uint32_t texel, uint32_t face, float fx, float fy)
        {
            const uint32_t axis = face / 2;
            const face_rect& r  = faces[face];
            const float x       = static_cast<float>(texel % atlas_w - r.x) - 1.0f + fx;
            const float y       = static_cast<float>(texel / atlas_w - r.y) - 1.0f + fy;
            Vector3 p;
            set(p, axis_u(axis), get(box_min, axis_u(axis)) + x * texel_size);
            set(p, axis_v(axis), get(box_min, axis_v(axis)) + y * texel_size);
            const bool centre = fx == 0.5f && fy == 0.5f;
            set(p, axis, centre ? height[texel] : texel_depth(texel, axis, info_normal(texel_info[texel]), Vector2(fx - 0.5f, fy - 0.5f)));
            return p;
        }

        float residue_mg()
        {
            return residue_depth * water_density * texel_size * texel_size * 1.0e6f;
        }

        // A swept cell contains one short piece of the drop's path. Store its line
        // in texel space rather than rounding the entire stream to the 4 mm grid.
        // The negative integers through 24 bits are exact in the existing RG32F
        // atlas. High 8 bits are residue mass, low 16 are read by rain_car_trail.
        uint32_t trail_line(float du, float dv, float radius, float& nx, float& ny)
        {
            // The dominant component of the perpendicular is one. This avoids
            // storing an angle or needing trigonometry in the pixel shader.
            const bool vertical = fabsf(dv) >= fabsf(du);
            const float slope = (du == 0.0f && dv == 0.0f) ? 0.0f : (vertical ? -du / dv : -dv / du);
            const uint32_t tilt = static_cast<uint32_t>((slope + 1.0f) * 15.0f + 0.5f);
            const float q = static_cast<float>(tilt) / 15.0f - 1.0f;
            nx = vertical ? 1.0f : q;
            ny = vertical ? q : 1.0f;
            const uint32_t width = static_cast<uint32_t>(clamp(radius / 0.0005f, 1.0f, 8.0f) + 0.5f) - 1u;
            return tilt | (vertical ? 0u : 32u) | (width << 13);
        }

        // micro droplets evaporate on the clock, which runs fast in dry, moving air and nearly stops in a downpour
        float micro_now(uint32_t texel)
        {
            const float left = max(0.0f, 1.0f - (clock - micro[texel * 2 + 1]) / micro_life);
            const float value = micro[texel * 2];
            const float mg = value < 0.0f ? static_cast<float>(static_cast<uint32_t>(-value) >> 16) * (residue_mg() / 255.0f) : value;
            return mg * left;
        }

        void queue_pending(uint32_t texel)
        {
            CarRainTexelGpu change;
            change.texel = texel;
            change.mass  = micro[texel * 2];
            change.stamp = micro[texel * 2 + 1];
            if (pending_slot[texel] >= 0)
            {
                texels_pending[pending_slot[texel]] = change;
            }
            else
            {
                pending_slot[texel] = static_cast<int32_t>(texels_pending.size());
                texels_pending.push_back(change);
            }
        }

        constexpr int32_t pending_fresh = -2; // claimed by a tile, it gets its slot once the tiles of the colour are done

        void micro_set(uint32_t texel, float value)
        {
            micro[texel * 2]     = value;
            micro[texel * 2 + 1] = clock;
            if (!context)
            {
                queue_pending(texel);
                return;
            }

            // the texel belongs to this tile's thread alone, a change already waiting is updated in place
            const int32_t slot = pending_slot[texel];
            if (slot >= 0)
            {
                texels_pending[slot].mass  = micro[texel * 2];
                texels_pending[slot].stamp = clock;
            }
            else if (slot != pending_fresh)
            {
                pending_slot[texel] = pending_fresh;
                context->fresh.push_back(texel);
            }
        }

        // how hard the contact line snags on a texel, per metre of contact radius
        // specks and scratches make every spot a little different, which is what makes a running drop zig-zag
        float pinning(uint32_t texel)
        {
            const uint32_t x   = texel % atlas_w;
            const uint32_t y   = texel / atlas_w;
            const float coarse = static_cast<float>(hash(x >> 2, y >> 2) & 0xffff) / 65535.0f;
            const float fine   = static_cast<float>(hash(x + 7919, y + 104729) & 0xffff) / 65535.0f;
            const float wet    = min(1.0f, micro_now(texel) / max(residue_mg(), 1e-6f));
            const float rough  = texel < snag.size() ? static_cast<float>(snag[texel]) / 255.0f : 0.0f;
            return water_drops::pinning(hysteresis_dry + (hysteresis_wet - hysteresis_dry) * wet) * (0.6f + 0.4f * coarse + 0.4f * fine + snag_pinning * rough);
        }

        // walks a point onto the paint, over an edge onto the neighbouring map, false once it has left the car
        bool project(uint8_t& face, Vector3& p, uint32_t& texel, Vector3& normal, float tolerance = transfer_tolerance)
        {
            // A step can cross one seam. Check both projections so a discontinuity in
            // either map can't move a drop across a gap to an unrelated panel.
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                Vector2 offset;
                if (!locate(face, p, texel, &offset))
                    return false;
                const uint32_t info = texel_info[texel];
                if (info_kind(info) == kind_empty)
                    return false;

                normal              = info_normal(info);
                const uint32_t axis = face / 2;
                const float depth   = texel_depth(texel, axis, normal, offset);
                if (fabsf(depth - get(p, axis)) > tolerance)
                    return false;
                set(p, axis, depth);
                if (info_kind(info) == kind_face)
                    return true;

                face      = face_of(normal);
                tolerance = transfer_tolerance;
            }
            return false;
        }

        void drop_remove(uint32_t index)
        {
            drop& d = drops[index];
            if (occupant[d.texel] == static_cast<int32_t>(index))
            {
                occupant[d.texel] = -1;
            }
            d.mass     = 0.0f;
            d.velocity = Vector3::Zero;
            if (context)
            {
                context->freed.push_back(index);
            }
            else
            {
                drops_free.push_back(index);
                push_heap(drops_free.begin(), drops_free.end(), greater<uint32_t>());
            }
        }

        // the lowest free slot, so the live drops stay packed at the front and the dead tail can be trimmed
        bool drop_allocate(uint32_t& index)
        {
            // trimming leaves slots past the end in the heap, they are always the largest, so once the smallest is past the end all are
            if (!drops_free.empty() && drops_free.front() >= drops.size())
            {
                drops_free.clear();
            }

            if (!drops_free.empty())
            {
                pop_heap(drops_free.begin(), drops_free.end(), greater<uint32_t>());
                index = drops_free.back();
                drops_free.pop_back();
                return true;
            }

            if (drops.size() < CarRain::drops_max)
            {
                index = static_cast<uint32_t>(drops.size());
                drops.emplace_back();
                return true;
            }

            return false;
        }

        // the first drop within reach of a circle on the paint, texel is where the circle's centre sits
        int32_t drop_touching(uint32_t texel, uint32_t face, const Vector3& p, float radius, int32_t ignore)
        {
            const face_rect& r  = faces[face];
            const int32_t x     = static_cast<int32_t>(texel % atlas_w);
            const int32_t y     = static_cast<int32_t>(texel / atlas_w);
            const int32_t reach = min(3, static_cast<int32_t>(ceilf((radius + 0.004f) / texel_size)));
            const int32_t x0    = max(x - reach, static_cast<int32_t>(r.x));
            const int32_t x1    = min(x + reach, static_cast<int32_t>(r.x + r.w) - 1);
            const int32_t y0    = max(y - reach, static_cast<int32_t>(r.y));
            const int32_t y1    = min(y + reach, static_cast<int32_t>(r.y + r.h) - 1);
            for (int32_t ty = y0; ty <= y1; ty++)
            {
                const int32_t* row = occupant.data() + static_cast<size_t>(ty) * atlas_w;
                for (int32_t tx = x0; tx <= x1; tx++)
                {
                    const int32_t other = row[tx];
                    if (other < 0 || other == ignore)
                        continue;
                    const drop& o     = drops[other];
                    const float touch = radius + radius_of(o.mass);
                    if ((o.position - p).LengthSquared() < touch * touch)
                        return other;
                }
            }
            return -1;
        }

        // the drops touch and become one, it sits at their centre of mass and carries their momentum
        void drop_merge(uint32_t survivor, uint32_t absorbed)
        {
            drop& a     = drops[survivor];
            drop& b     = drops[absorbed];
            const float mass = a.mass + b.mass;
            Vector3 p   = (a.position * a.mass + b.position * b.mass) / mass;
            a.velocity  = (a.velocity * a.mass + b.velocity * b.mass) / mass;
            uint8_t face = a.face;
            if (b.mass > a.mass)
            {
                a.seed = b.seed;
                face   = b.face;
            }
            a.mass = mass;
            wash(CarRain::WashKind::Merge, survivor, a.texel, absorbed);
            drop_remove(absorbed);

            uint32_t texel;
            Vector3 normal;
            if (project(face, p, texel, normal))
            {
                // over an edge onto another map, out of reach of this tile's thread, it stays where it is
                if (context && texel != a.texel && !context->holds(texel))
                {
                    return;
                }

                if (occupant[a.texel] == static_cast<int32_t>(survivor))
                {
                    occupant[a.texel] = -1;
                }
                a.position = p;
                a.face     = face;
                a.texel    = texel;
                a.normal   = normal;
            }
        }

        // a running drop gathers the micro droplets under it and wets the paint behind it with a thin residue
        void drop_sweep(uint32_t index)
        {
            drop& d            = drops[index];
            const float radius = radius_of(d.mass);
            const face_rect& r = faces[d.face];
            const int32_t x    = static_cast<int32_t>(d.texel % atlas_w);
            const int32_t y    = static_cast<int32_t>(d.texel / atlas_w);
            const int32_t reach = radius > texel_size * 0.5f ? 1 : 0;
            const float residue = residue_mg();

            // texel centres in the map's plane, as texel_position() places them
            const uint32_t axis    = d.face / 2;
            const float origin_u   = get(box_min, axis_u(axis)) + (0.5f - 1.0f - static_cast<float>(r.x)) * texel_size;
            const float origin_v   = get(box_min, axis_v(axis)) + (0.5f - 1.0f - static_cast<float>(r.y)) * texel_size;
            const float drop_u     = get(d.position, axis_u(axis));
            const float drop_v     = get(d.position, axis_v(axis));
            const float drop_a     = get(d.position, axis);
            const float footprint  = radius + texel_size * 0.5f;
            const float footprint2 = footprint * footprint;
            float nx, ny;
            const uint32_t line = trail_line(get(d.velocity, axis_u(axis)), get(d.velocity, axis_v(axis)), radius, nx, ny);
            for (int32_t dy = -reach; dy <= reach; dy++)
            {
                const int32_t ty = y + dy;
                if (ty < static_cast<int32_t>(r.y) || ty >= static_cast<int32_t>(r.y + r.h))
                    continue;
                const float gap_v = origin_v + static_cast<float>(ty) * texel_size - drop_v;
                for (int32_t dx = -reach; dx <= reach; dx++)
                {
                    const int32_t tx = x + dx;
                    if (tx < static_cast<int32_t>(r.x) || tx >= static_cast<int32_t>(r.x + r.w))
                        continue;
                    const uint32_t t = static_cast<uint32_t>(ty) * atlas_w + static_cast<uint32_t>(tx);
                    if (info_kind(texel_info[t]) != kind_face)
                        continue;
                    const float gap_u = origin_u + static_cast<float>(tx) * texel_size - drop_u;
                    // the corners of the window lie outside a round footprint
                    if (dx != 0 || dy != 0)
                    {
                        const float gap_a = height[t] - drop_a;
                        if (gap_u * gap_u + gap_v * gap_v + gap_a * gap_a > footprint2)
                            continue;
                    }

                    const float gathered = micro_now(t);
                    const float left     = min(residue, max(0.0f, d.mass * 1.0e6f + gathered - 0.05f));
                    const float offset   = (gap_u * nx + gap_v * ny) / texel_size;
                    const uint32_t bias  = static_cast<uint32_t>(clamp(offset * 42.0f + 63.0f, 0.0f, 126.0f) + 0.5f);
                    const uint32_t mass  = static_cast<uint32_t>(left * 255.0f / residue + 0.5f);
                    d.mass              += (gathered - static_cast<float>(mass) * (residue / 255.0f)) * 1.0e-6f;
                    micro_set(t, -static_cast<float>(line | (bias << 6) | (mass << 16)));
                    wash(CarRain::WashKind::Sweep, index, t);
                }
            }
        }

        bool drop_spawn(uint32_t texel, uint8_t face, const Vector3& p, float mass)
        {
            if (occupant[texel] >= 0)
            {
                drops[occupant[texel]].mass += mass;
                return true;
            }

            uint32_t index;
            if (!drop_allocate(index))
                return false;

            drop& d    = drops[index];
            d          = drop();
            d.position = p;
            d.normal   = info_normal(texel_info[texel]);
            d.mass     = mass;
            d.seed     = random01();
            d.texel    = texel;
            d.face     = face;
            occupant[texel] = static_cast<int32_t>(index);
            return true;
        }

        void impact(uint32_t texel, uint8_t face, float mass)
        {
            const Vector3 p = texel_position(texel, face, random01(), random01());

            // landing on a drop it joins it
            const int32_t hit = drop_touching(texel, face, p, radius_of(mass), -1);
            if (hit >= 0)
            {
                drops[hit].mass += mass;
                return;
            }

            // small impacts stay micro droplets until a texel holds enough of them to coalesce
            const float total = micro_now(texel) * 1.0e-6f + mass;
            if (total >= drop_mass_nucleate && drop_spawn(texel, face, p, total))
            {
                micro_set(texel, 0.0f);
                return;
            }
            micro_set(texel, total * 1.0e6f);
        }

        void rain(const CarRain::Conditions& c, float dt)
        {
            if (c.rain <= 0.0f || c.exposure <= 0.0f || face_texels.empty())
                return;

            // in the car's frame the rain comes at it, faces looking forward catch more the faster it goes
            const Vector3 relative    = rain_relative(c);
            const Vector3 down        = c.gravity.Normalized();
            const float share         = static_cast<float>(face_texels.size()) / static_cast<float>(rain_samples);
            const float texel_area    = texel_size * texel_size;

            // where the samples land and how many impacts each takes, every sample draws from its own hash so the threads agree
            const uint32_t seed = static_cast<uint32_t>(random01() * 16777216.0f);
            rain_hits.resize(rain_samples);
            auto sample = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    rain_sample& hit     = rain_hits[i];
                    hit.count            = 0;
                    const uint32_t pick  = hash(seed, i * 2);
                    const uint32_t texel = face_texels[pick % face_texels.size()];
                    const Vector3 n      = info_normal(texel_info[texel]);
                    // Gusts reach exposed side windows even in a calm mean flow.
                    // Only direct wind-driven rain can reach downward-facing panels.
                    const float mean     = -n.Dot(relative);
                    float approach       = max(0.0f, mean);
                    if (n.Dot(down) <= 0.3f)
                    {
                        approach += (rain_approach(mean) - approach) * (1.0f - CarRain::GetTexelShelter(texel));
                    }
                    if (approach <= 0.0f)
                        continue;

                    const uint8_t face   = face_at(texel);
                    const float area     = texel_area / max(fabsf(get(n, face / 2)), 0.3f);
                    const float expected = rain_impacts(c.rain, approach, area) * dt * share * c.exposure;
                    const float u        = static_cast<float>(hash(seed, i * 2 + 1) >> 8) / 16777216.0f;
                    hit.texel            = texel;
                    hit.face             = face;
                    hit.count            = static_cast<uint32_t>(expected + u);
                }
            };
            SP_PROFILE_CPU_START("car_rain_sample");
            ThreadPool::ParallelLoop(sample, rain_samples);
            SP_PROFILE_CPU_END();

            // impacts join drops and seed new ones, they land one at a time
            SP_PROFILE_CPU_START("car_rain_land");
            for (const rain_sample& hit : rain_hits)
            {
                for (uint32_t k = 0; k < hit.count; k++)
                {
                    impact(hit.texel, hit.face, rain_mass_sample(c.rain, random01()));
                }
            }
            SP_PROFILE_CPU_END();
        }

        // what the paint, the car's motion and the air do to one drop, touches nothing but the drop
        void drop_force(drop& d, const Vector3& specific, const Vector3& air, const Vector3& air_dir, float dryness, float dt)
        {
            const float radius = radius_of(d.mass);
            const Vector3& n   = d.normal;

            // the air skimming the paint, slowed inside the boundary layer and nearly still in the wake behind the car
            Vector3 flow       = air - n * air.Dot(n);
            flow              *= boundary_layer * (air_dir.Dot(n) > 0.2f ? wake_shelter : 1.0f);
            const float flow_speed = flow.Length();

            const Vector3 force = specific * d.mass + drag(flow, radius);

            // pulled off the paint harder than surface tension holds it, it drips or is thrown off
            const float normal_force = force.Dot(n);
            if (normal_force > hold_off(radius))
            {
                d.state = state_detached;
                return;
            }

            Vector3 along   = force - n * normal_force;
            const float pin = pinning(d.texel) * radius;

            // the contact line advances where it snags the least, so a running drop veers towards wet paint and
            // away from specks, which is how it finds and keeps to the paths earlier drops wetted
            const float speed = d.velocity.Length();
            if (speed > 1e-4f)
            {
                const Vector3 ahead = d.velocity / speed;
                const Vector3 side  = n.Cross(ahead).Normalized();
                uint32_t texel_left, texel_right;
                if (locate(d.face, d.position + (ahead + side) * radius, texel_left) && locate(d.face, d.position + (ahead - side) * radius, texel_right))
                {
                    along += side * ((pinning(texel_right) - pinning(texel_left)) * radius * 0.5f);
                }
            }

            d.velocity = slide(d.velocity, d.mass, along, pin, radius, dt);

            // the cap deforms by how close the push comes to tearing the contact line loose
            d.lean = along / max(pin, 1e-9f);
            const float lean_length = d.lean.Length();
            if (lean_length > 2.0f)
            {
                d.lean *= 2.0f / lean_length;
            }

            d.mass -= evaporation(radius, dryness, flow_speed) * dt;
            if (d.mass < drop_mass_min)
            {
                d.state = state_evaporated;
            }
        }

        void drop_walk(uint32_t index, float speed, float step, uint32_t first, uint32_t steps);

        void drop_move(uint32_t index, float dt)
        {
            drop& d = drops[index];
            if (d.state == state_detached)
            {
                wash(CarRain::WashKind::Lost, index, d.texel);
                drop_remove(index);
                return;
            }
            if (d.state == state_evaporated)
            {
                micro_set(d.texel, micro_now(d.texel) + max(d.mass, 0.0f) * 1.0e6f);
                wash(CarRain::WashKind::Settle, index, d.texel);
                drop_remove(index);
                return;
            }

            const float speed = d.velocity.Length();
            if (speed <= 0.0f)
                return;

            const uint32_t steps = min(steps_max, max(1u, static_cast<uint32_t>(ceilf(speed * dt / (step_texels * texel_size)))));
            const float step     = speed * dt / static_cast<float>(steps);
            drop_walk(index, speed, step, 0, steps);
        }

        void drop_walk(uint32_t index, float speed, float step, uint32_t first, uint32_t steps)
        {
            drop& d = drops[index];
            for (uint32_t s = first; s < steps; s++)
            {
                Vector3 p    = d.position + d.velocity * (step / speed);
                uint8_t face = d.face;
                uint32_t texel;
                Vector3 normal;
                // off the paint, it runs over an edge into the air and drips away
                if (!project(face, p, texel, normal))
                {
                    wash(CarRain::WashKind::Lost, index, d.texel);
                    drop_remove(index);
                    return;
                }

                // past the reach of its tile's thread it waits for the serial pass, it picks up from this substep
                if (context && texel != d.texel && !context->holds(texel))
                {
                    move_resume resume;
                    resume.drop  = index;
                    resume.first = s;
                    resume.steps = steps;
                    resume.speed = speed;
                    resume.step  = step;
                    context->resumes.push_back(resume);
                    return;
                }

                d.position = p;
                d.face     = face;
                d.normal   = normal;
                Vector3 v  = d.velocity - d.normal * d.velocity.Dot(d.normal);
                const float v_length = v.Length();
                d.velocity = v_length > 1e-6f ? v * (speed / v_length) : Vector3::Zero;
                if (d.velocity == Vector3::Zero)
                    break;

                if (texel == d.texel)
                    continue;

                if (occupant[d.texel] == static_cast<int32_t>(index))
                {
                    occupant[d.texel] = -1;
                }
                d.texel = texel;
                drop_sweep(index);
                if (d.mass < drop_mass_min)
                {
                    wash(CarRain::WashKind::Settle, index, d.texel);
                    drop_remove(index);
                    return;
                }

                for (uint32_t m = 0; m < merges_max; m++)
                {
                    const int32_t other = drop_touching(d.texel, d.face, d.position, radius_of(d.mass), static_cast<int32_t>(index));
                    if (other < 0)
                        break;
                    drop_merge(index, static_cast<uint32_t>(other));
                }

                // a drop already sits there, it swallows it too
                if (occupant[d.texel] >= 0 && occupant[d.texel] != static_cast<int32_t>(index))
                {
                    drop_merge(index, static_cast<uint32_t>(occupant[d.texel]));
                }
                occupant[d.texel] = static_cast<int32_t>(index);
            }
        }

        // the tiles in four colours, a colour's tiles never border each other, ranked colour by colour
        void build_tiles()
        {
            tiles_x = (atlas_w + tile_size - 1) / tile_size;
            tiles_y = (atlas_h + tile_size - 1) / tile_size;
            tile_rank.assign(tiles_x * tiles_y, 0);
            tile_order.assign(tiles_x * tiles_y, 0);
            uint32_t rank = 0;
            for (uint32_t colour = 0; colour < 4; colour++)
            {
                colour_first[colour] = rank;
                for (uint32_t ty = colour / 2; ty < tiles_y; ty += 2)
                {
                    for (uint32_t tx = colour % 2; tx < tiles_x; tx += 2)
                    {
                        tile_order[rank]            = ty * tiles_x + tx;
                        tile_rank[ty * tiles_x + tx] = rank++;
                    }
                }
            }
            colour_first[4] = rank;
        }

        // every live drop moves on the thread of its tile, colour after colour, what ran past its tile finishes alone
        void move_drops(float dt)
        {
            const uint32_t count      = static_cast<uint32_t>(drops.size());
            const uint32_t tile_count = tiles_x * tiles_y;
            if (count == 0 || tile_count == 0)
                return;

            // bucket the live drops by ranked tile, a counting sort keeps every tile's drops in slot order
            SP_PROFILE_CPU_START("car_rain_bucket");
            tile_first.assign(tile_count + 1, 0);
            for (uint32_t i = 0; i < count; i++)
            {
                const drop& d = drops[i];
                if (d.mass > 0.0f)
                {
                    const uint32_t tile = (d.texel / atlas_w / tile_size) * tiles_x + (d.texel % atlas_w) / tile_size;
                    tile_first[tile_rank[tile] + 1]++;
                }
            }
            for (uint32_t r = 0; r < tile_count; r++)
            {
                tile_first[r + 1] += tile_first[r];
            }
            tile_cursor.assign(tile_first.begin(), tile_first.end() - 1);
            tile_drops.resize(tile_first[tile_count]);
            for (uint32_t i = 0; i < count; i++)
            {
                const drop& d = drops[i];
                if (d.mass > 0.0f)
                {
                    const uint32_t tile = (d.texel / atlas_w / tile_size) * tiles_x + (d.texel % atlas_w) / tile_size;
                    tile_drops[tile_cursor[tile_rank[tile]]++] = i;
                }
            }
            SP_PROFILE_CPU_END();

            resumes.clear();
            for (uint32_t colour = 0; colour < 4; colour++)
            {
                tiles_busy.clear();
                for (uint32_t r = colour_first[colour]; r < colour_first[colour + 1]; r++)
                {
                    if (tile_first[r + 1] > tile_first[r])
                    {
                        tiles_busy.push_back(r);
                    }
                }
                if (tiles_busy.empty())
                    continue;
                if (contexts.size() < tiles_busy.size())
                {
                    contexts.resize(tiles_busy.size());
                }

                auto move_tiles = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t k = start; k < end; k++)
                    {
                        const uint32_t r    = tiles_busy[k];
                        const uint32_t tile = tile_order[r];
                        move_context& ctx   = contexts[k];
                        ctx.washes.clear();
                        ctx.fresh.clear();
                        ctx.freed.clear();
                        ctx.resumes.clear();
                        ctx.x_min = static_cast<int32_t>((tile % tiles_x) * tile_size) - tile_margin;
                        ctx.y_min = static_cast<int32_t>((tile / tiles_x) * tile_size) - tile_margin;
                        ctx.x_max = ctx.x_min + static_cast<int32_t>(tile_size) - 1 + 2 * tile_margin;
                        ctx.y_max = ctx.y_min + static_cast<int32_t>(tile_size) - 1 + 2 * tile_margin;

                        context = &ctx;
                        for (uint32_t j = tile_first[r]; j < tile_first[r + 1]; j++)
                        {
                            const uint32_t index = tile_drops[j];
                            // a neighbour may have swallowed it already
                            if (drops[index].mass > 0.0f)
                            {
                                drop_move(index, dt);
                            }
                        }
                        context = nullptr;
                    }
                };
                SP_PROFILE_CPU_START("car_rain_tiles");
                ThreadPool::ParallelLoop(move_tiles, static_cast<uint32_t>(tiles_busy.size()));
                SP_PROFILE_CPU_END();

                // in tile order, so the dirt sees the same story every run
                SP_PROFILE_CPU_START("car_rain_gather");
                uint32_t pending_end = static_cast<uint32_t>(texels_pending.size());
                for (uint32_t k = 0; k < tiles_busy.size(); k++)
                {
                    contexts[k].pending_base = pending_end;
                    pending_end += static_cast<uint32_t>(contexts[k].fresh.size());
                }
                texels_pending.resize(pending_end);
                auto claim_pending = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t k = start; k < end; k++)
                    {
                        const move_context& ctx = contexts[k];
                        for (uint32_t i = 0; i < ctx.fresh.size(); i++)
                        {
                            const uint32_t texel    = ctx.fresh[i];
                            const uint32_t slot     = ctx.pending_base + i;
                            CarRainTexelGpu& change = texels_pending[slot];
                            change.texel            = texel;
                            change.mass             = micro[texel * 2];
                            change.stamp            = micro[texel * 2 + 1];
                            pending_slot[texel]     = static_cast<int32_t>(slot);
                        }
                    }
                };
                ThreadPool::ParallelLoop(claim_pending, static_cast<uint32_t>(tiles_busy.size()));
                for (uint32_t k = 0; k < tiles_busy.size(); k++)
                {
                    const move_context& ctx = contexts[k];
                    washes.insert(washes.end(), ctx.washes.begin(), ctx.washes.end());
                    for (uint32_t index : ctx.freed)
                    {
                        drops_free.push_back(index);
                        push_heap(drops_free.begin(), drops_free.end(), greater<uint32_t>());
                    }
                    resumes.insert(resumes.end(), ctx.resumes.begin(), ctx.resumes.end());
                }
                SP_PROFILE_CPU_END();
            }

            SP_PROFILE_CPU_START("car_rain_resume");
            for (const move_resume& resume : resumes)
            {
                if (drops[resume.drop].mass > 0.0f)
                {
                    drop_walk(resume.drop, resume.speed, resume.step, resume.first, resume.steps);
                }
            }
            SP_PROFILE_CPU_END();
        }

        void step(const CarRain::Conditions& c, float dt)
        {
            // the air saturates in the rain and dries out over minutes after it
            const bool raining   = c.rain > 0.0f && c.exposure > 0.0f;
            humidity             = humidity_step(humidity, raining, dt);
            const float dryness  = max(0.0f, 1.0f - humidity);

            const Vector3 air     = c.wind - c.velocity;
            const float air_speed = air.Length();
            const Vector3 air_dir = air_speed > 0.01f ? air / air_speed : Vector3::Zero;
            clock += dt * (dryness / (1.0f - humidity_rain)) * ventilation(air_speed * boundary_layer, micro_radius);

            // in the car's frame everything on it feels gravity minus the car's own acceleration
            const Vector3 specific = c.gravity - c.acceleration;

            SP_PROFILE_CPU_START("car_rain_impacts");
            rain(c, dt);
            SP_PROFILE_CPU_END();

            SP_PROFILE_CPU_START("car_rain_forces");
            const uint32_t count = static_cast<uint32_t>(drops.size());
            auto forces = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    drop& d = drops[i];
                    if (d.mass > 0.0f)
                    {
                        d.state = state_held;
                        drop_force(d, specific, air, air_dir, dryness, dt);
                    }
                }
            };
            if (count > 0)
            {
                ThreadPool::ParallelLoop(forces, count);
            }
            SP_PROFILE_CPU_END();

            // moving drops merge and write the paint
            SP_PROFILE_CPU_START("car_rain_moves");
            move_drops(dt);
            SP_PROFILE_CPU_END();
        }

        // horizon based occlusion over the map the texel belongs to, the outermost paint of every part is in it, so a fender
        // lip closes over the arch, the shoulder over the sill and the bumper over the valance, measured above the local
        // slope so a curved panel does not shelter itself, slope and bend come from the heights a few centimetres either
        // side, not from the vertex normals, which disagree with the flat triangles the maps hold and would trace every
        // triangle edge, a hollow at that scale is a crease that holds dirt, a drop off is an edge the air and every touch wipe
        void bake_shape()
        {
            SP_PROFILE_CPU();

            const uint32_t texel_count = atlas_w * atlas_h;
            shelter.assign(texel_count, 0);
            convexity.assign(texel_count, 0);
            snag.assign(texel_count, 0);
            if (face_texels.empty())
                return;

            const float reach      = max(2.0f, shelter_reach / texel_size);
            const float edge_reach = max(1.5f, convexity_reach / texel_size);
            const float edge_m     = edge_reach * texel_size;
            vector<float> raw_shelter(texel_count, 0.0f);
            vector<float> raw_convexity(texel_count, 0.0f);
            auto walk = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const uint32_t texel = face_texels[i];
                    const uint8_t face   = face_at(texel);
                    const uint32_t axis  = face / 2;
                    const float sign     = (face & 1) ? -1.0f : 1.0f;
                    const face_rect& r   = faces[face];
                    const float x        = static_cast<float>(texel % atlas_w - r.x) + 0.5f;
                    const float y        = static_cast<float>(texel / atlas_w - r.y) + 0.5f;
                    const Vector3 n      = info_normal(texel_info[texel]);
                    const float nu       = get(n, axis_u(axis));
                    const float nv       = get(n, axis_v(axis));
                    const float na       = max(fabsf(get(n, axis)), 0.2f);
                    const float k0       = sign * height[texel];
                    const float turn     = static_cast<float>(hash(texel, 0x5bd1e995u) & 0xffff) / 65535.0f;

                    auto sample = [&](float sx, float sy, float& key)
                    {
                        if (sx < 0.0f || sy < 0.0f || sx >= static_cast<float>(r.w) || sy >= static_cast<float>(r.h))
                            return false;
                        const uint32_t t = (r.y + static_cast<uint32_t>(sy)) * atlas_w + r.x + static_cast<uint32_t>(sx);
                        if (height[t] == surface_none)
                            return false;
                        key = sign * height[t];
                        return true;
                    };

                    float occlusion = 0.0f;
                    float bend      = 0.0f;
                    for (uint32_t a = 0; a < shelter_axes; a++)
                    {
                        const float angle = (static_cast<float>(a) + turn) * (pi / static_cast<float>(shelter_axes));
                        const float du    = cosf(angle);
                        const float dv    = sinf(angle);

                        // the surface either side, a missing side is the paint running off an edge
                        float ahead, behind;
                        const bool has_ahead  = sample(x + du * edge_reach, y + dv * edge_reach, ahead);
                        const bool has_behind = sample(x - du * edge_reach, y - dv * edge_reach, behind);
                        float slope;
                        if (has_ahead && has_behind)
                        {
                            slope = (ahead - behind) / (2.0f * edge_m);
                            bend += ((ahead + behind) * 0.5f - k0) / edge_m;
                        }
                        else
                        {
                            slope = -(nu * du + nv * dv) / na;
                            bend += (has_ahead || has_behind) ? -0.5f : -1.0f;
                        }

                        for (float side = 1.0f; side >= -1.0f; side -= 2.0f)
                        {
                            const float slope_side = slope * side;
                            float horizon          = slope_side / sqrtf(1.0f + slope_side * slope_side);
                            for (uint32_t s = 0; s < shelter_steps; s++)
                            {
                                const float distance = powf(reach, static_cast<float>(s + 1) / static_cast<float>(shelter_steps));
                                float key;
                                if (!sample(x + du * distance * side, y + dv * distance * side, key))
                                    continue;
                                const float dm    = distance * texel_size;
                                const float dk    = key - k0;
                                const float sin_h = dk / sqrtf(dk * dk + dm * dm);
                                if (sin_h > horizon)
                                {
                                    const float falloff = 1.0f - (distance / reach) * (distance / reach);
                                    occlusion          += (sin_h - horizon) * falloff;
                                    horizon             = sin_h;
                                }
                            }
                        }
                    }
                    occlusion /= static_cast<float>(shelter_axes * 2);
                    bend      /= static_cast<float>(shelter_axes);

                    const float hollow       = clamp((bend - facet_bend) / 0.15f, 0.0f, 1.0f);
                    raw_shelter[texel]       = clamp((occlusion - 0.02f) * 1.8f + hollow * 0.6f, 0.0f, 1.0f);
                    raw_convexity[texel]     = clamp((-bend - facet_bend) / 0.15f, 0.0f, 1.0f);
                }
            };
            ThreadPool::ParallelLoop(walk, static_cast<uint32_t>(face_texels.size()));

            // the jittered directions leave a grain, an average over the paint of the same map smooths it
            auto smooth = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const uint32_t texel = face_texels[i];
                    const face_rect& r   = faces[face_at(texel)];
                    const int32_t x      = static_cast<int32_t>(texel % atlas_w);
                    const int32_t y      = static_cast<int32_t>(texel / atlas_w);
                    float sum_shelter    = 0.0f;
                    float sum_convexity  = 0.0f;
                    float weight         = 0.0f;
                    for (int32_t dy = -2; dy <= 2; dy++)
                    {
                        for (int32_t dx = -2; dx <= 2; dx++)
                        {
                            const int32_t tx = x + dx;
                            const int32_t ty = y + dy;
                            if (tx < static_cast<int32_t>(r.x) || tx >= static_cast<int32_t>(r.x + r.w) || ty < static_cast<int32_t>(r.y) || ty >= static_cast<int32_t>(r.y + r.h))
                                continue;
                            const uint32_t t = static_cast<uint32_t>(ty) * atlas_w + static_cast<uint32_t>(tx);
                            if (info_kind(texel_info[t]) != kind_face)
                                continue;
                            sum_shelter   += raw_shelter[t];
                            sum_convexity += raw_convexity[t];
                            weight        += 1.0f;
                        }
                    }
                    weight             = max(weight, 1.0f);
                    shelter[texel]     = static_cast<uint8_t>(clamp(sum_shelter / weight, 0.0f, 1.0f) * 255.0f + 0.5f);
                    convexity[texel]   = static_cast<uint8_t>(clamp(sum_convexity / weight, 0.0f, 1.0f) * 255.0f + 0.5f);
                }
            };
            ThreadPool::ParallelLoop(smooth, static_cast<uint32_t>(face_texels.size()));

            double mean_shelter   = 0.0;
            double mean_convexity = 0.0;
            for (uint32_t texel : face_texels)
            {
                mean_shelter   += shelter[texel];
                mean_convexity += convexity[texel];
            }
            SP_LOG_INFO("car rain, shape baked, mean shelter %.3f, mean convexity %.3f", mean_shelter / (255.0 * face_texels.size()), mean_convexity / (255.0 * face_texels.size()));
        }

        bool bake(Entity* root, Entity* body)
        {
            SP_PROFILE_CPU();

            // A model swap keeps the physics root. Walk the new body directly, even
            // before the world's render list refreshes. Wheels are separate siblings.
            vector<Entity*> parts = { body };
            body->GetDescendants(&parts);
            const Vector3 root_position   = root->GetPosition();
            const Quaternion root_inverse = root->GetRotation().Inverse();
            vector<Vector3> positions;
            vector<Vector3> normals;
            vector<uint32_t> indices;
            vector<uint32_t> mesh_indices;
            vector<RHI_Vertex_PosTexNorTan> mesh_vertices;
            for (Entity* entity : parts)
            {
                if (!entity || !entity->GetActive())
                    continue;

                Render* render = entity->GetComponent<Render>();
                if (!render || !render->GetMesh() || render->HasInstancing())
                    continue;

                render->GetMesh()->GetGeometry(render->GetSubMeshIndex(), &mesh_indices, &mesh_vertices);
                // Keep the millimetre detail when the car is kilometres from the world origin.
                Matrix linear = entity->GetMatrix();
                const Vector3 offset = linear.GetTranslation() - root_position;
                linear.m30 = linear.m31 = linear.m32 = 0.0f;
                const uint32_t base  = static_cast<uint32_t>(positions.size());
                for (const RHI_Vertex_PosTexNorTan& vertex : mesh_vertices)
                {
                    positions.push_back(root_inverse * (vertex.get_position() * linear + offset));
                    normals.push_back(root_inverse * (vertex.get_normal() * linear).Normalized());
                }
                for (uint32_t index : mesh_indices)
                {
                    indices.push_back(index < mesh_vertices.size() ? base + index : base);
                }
            }
            if (indices.size() < 3)
                return false;

            box_max = Vector3(-FLT_MAX, -FLT_MAX, -FLT_MAX);
            box_min = Vector3(FLT_MAX, FLT_MAX, FLT_MAX);
            for (const Vector3& p : positions)
            {
                box_min = Vector3(min(box_min.x, p.x), min(box_min.y, p.y), min(box_min.z, p.z));
                box_max = Vector3(max(box_max.x, p.x), max(box_max.y, p.y), max(box_max.z, p.z));
            }
            box_min -= Vector3(0.01f, 0.01f, 0.01f);
            box_max += Vector3(0.01f, 0.01f, 0.01f);
            const Vector3 size = box_max - box_min;

            // the six maps in three rows, +x -x, +y -y, +z -z, the texel grows until the atlas fits
            texel_size = texel_size_min;
            for (;;)
            {
                for (uint32_t f = 0; f < 6; f++)
                {
                    const uint32_t axis = f / 2;
                    faces[f].w = static_cast<uint32_t>(ceilf(get(size, axis_u(axis)) / texel_size)) + 2;
                    faces[f].h = static_cast<uint32_t>(ceilf(get(size, axis_v(axis)) / texel_size)) + 2;
                }
                atlas_w = max(faces[0].w * 2, max(faces[2].w * 2, faces[4].w * 2));
                atlas_h = faces[0].h + faces[2].h + faces[4].h;
                if (atlas_w <= atlas_max && atlas_h <= atlas_max && atlas_w * atlas_h <= texels_cap)
                    break;
                texel_size *= 1.1f;
            }
            uint32_t row = 0;
            for (uint32_t f = 0; f < 6; f += 2)
            {
                faces[f].x     = 0;
                faces[f].y     = row;
                faces[f + 1].x = faces[f].w;
                faces[f + 1].y = row;
                row           += faces[f].h;
            }

            // software raster, each map keeps the paint furthest out along its axis and side
            const uint32_t texel_count = atlas_w * atlas_h;
            vector<float> best(texel_count, -FLT_MAX);
            vector<Vector3> best_normal(texel_count, Vector3::Zero);
            height.assign(texel_count, surface_none);
            for (size_t i = 0; i + 2 < indices.size(); i += 3)
            {
                const uint32_t i0 = indices[i];
                const uint32_t i1 = indices[i + 1];
                const uint32_t i2 = indices[i + 2];
                const Vector3& p0 = positions[i0];
                const Vector3& p1 = positions[i1];
                const Vector3& p2 = positions[i2];
                Vector3 geometric = (p1 - p0).Cross(p2 - p0);
                const float length = geometric.Length();
                if (length < 1e-12f)
                    continue;
                geometric /= length;
                if (geometric.Dot(normals[i0] + normals[i1] + normals[i2]) < 0.0f)
                {
                    geometric = -geometric;
                }

                for (uint32_t f = 0; f < 6; f++)
                {
                    const uint32_t axis = f / 2;
                    const float sign    = (f & 1) ? -1.0f : 1.0f;
                    if (get(geometric, axis) * sign <= 0.02f)
                        continue;

                    const uint32_t u   = axis_u(axis);
                    const uint32_t v   = axis_v(axis);
                    const face_rect& r = faces[f];
                    const float x0 = (get(p0, u) - get(box_min, u)) / texel_size + 1.0f;
                    const float y0 = (get(p0, v) - get(box_min, v)) / texel_size + 1.0f;
                    const float x1 = (get(p1, u) - get(box_min, u)) / texel_size + 1.0f;
                    const float y1 = (get(p1, v) - get(box_min, v)) / texel_size + 1.0f;
                    const float x2 = (get(p2, u) - get(box_min, u)) / texel_size + 1.0f;
                    const float y2 = (get(p2, v) - get(box_min, v)) / texel_size + 1.0f;
                    const float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
                    if (fabsf(area) < 1e-9f)
                        continue;

                    auto write = [&](uint32_t tx, uint32_t ty, float w0, float w1, float w2)
                    {
                        const uint32_t texel = (r.y + ty) * atlas_w + r.x + tx;
                        const float key      = sign * (get(p0, axis) * w0 + get(p1, axis) * w1 + get(p2, axis) * w2);
                        if (key <= best[texel])
                            return;
                        best[texel]   = key;
                        height[texel] = key * sign;
                        Vector3 n     = (normals[i0] * w0 + normals[i1] * w1 + normals[i2] * w2).Normalized();
                        best_normal[texel] = n.Dot(geometric) > 0.3f ? n : geometric;
                    };

                    const int32_t min_x = max(0, static_cast<int32_t>(floorf(min(x0, min(x1, x2)))));
                    const int32_t min_y = max(0, static_cast<int32_t>(floorf(min(y0, min(y1, y2)))));
                    const int32_t max_x = min(static_cast<int32_t>(r.w) - 1, static_cast<int32_t>(floorf(max(x0, max(x1, x2)))));
                    const int32_t max_y = min(static_cast<int32_t>(r.h) - 1, static_cast<int32_t>(floorf(max(y0, max(y1, y2)))));
                    bool covered = false;
                    for (int32_t ty = min_y; ty <= max_y; ty++)
                    {
                        for (int32_t tx = min_x; tx <= max_x; tx++)
                        {
                            const float px = static_cast<float>(tx) + 0.5f;
                            const float py = static_cast<float>(ty) + 0.5f;
                            const float w0 = ((x1 - px) * (y2 - py) - (y1 - py) * (x2 - px)) / area;
                            const float w1 = ((x2 - px) * (y0 - py) - (y2 - py) * (x0 - px)) / area;
                            const float w2 = 1.0f - w0 - w1;
                            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f)
                                continue;
                            covered = true;
                            write(static_cast<uint32_t>(tx), static_cast<uint32_t>(ty), w0, w1, w2);
                        }
                    }

                    // a sliver smaller than a texel still leaves its mark
                    if (!covered)
                    {
                        const float cx = (x0 + x1 + x2) / 3.0f;
                        const float cy = (y0 + y1 + y2) / 3.0f;
                        if (cx >= 0.0f && cy >= 0.0f && cx < static_cast<float>(r.w) && cy < static_cast<float>(r.h))
                        {
                            write(static_cast<uint32_t>(cx), static_cast<uint32_t>(cy), 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f);
                        }
                    }
                }
            }

            // each texel belongs to the map its normal looks along, the rest is handed over to that map
            surface.assign(texel_count, surface_none);
            texel_info.assign(texel_count, 0);
            face_texels.clear();
            for (uint32_t f = 0; f < 6; f++)
            {
                const uint32_t axis = f / 2;
                const float sign    = (f & 1) ? -1.0f : 1.0f;
                const face_rect& r  = faces[f];
                for (uint32_t ty = 0; ty < r.h; ty++)
                {
                    for (uint32_t tx = 0; tx < r.w; tx++)
                    {
                        const uint32_t texel = (r.y + ty) * atlas_w + r.x + tx;
                        if (best[texel] == -FLT_MAX)
                            continue;

                        const Vector3& n  = best_normal[texel];
                        const bool own    = face_of(n) == f && get(n, axis) * sign > 0.0f;
                        texel_info[texel] = pack_info(n, own ? kind_face : kind_other);
                        if (own)
                        {
                            surface[texel] = height[texel];
                            face_texels.push_back(texel);
                        }
                    }
                }
            }

            if (face_texels.empty())
                return false;
            bake_shape();

            micro.assign(static_cast<size_t>(texel_count) * 2, 0.0f);
            occupant.assign(texel_count, -1);
            pending_slot.assign(texel_count, -1);
            drops.clear();
            drops_free.clear();
            texels_pending.clear();
            build_tiles();
            atlas_body_id = body->GetObjectId();

            SP_LOG_INFO("car rain, %zu triangles baked into a %ux%u atlas of %.1f mm texels, %zu of them paint", indices.size() / 3, atlas_w, atlas_h, texel_size * 1000.0f, face_texels.size());
            return true;
        }

        // the car has been standing in this weather a while before anyone got in
        void prewarm(const CarRain::Conditions& conditions)
        {
            if (conditions.rain <= 0.0f)
                return;

            CarRain::Conditions parked = conditions;
            parked.velocity            = Vector3::Zero;
            parked.acceleration        = Vector3::Zero;
            humidity                   = humidity_rain;
            for (float t = 0.0f; t < prewarm_seconds; t += prewarm_step)
            {
                step(parked, prewarm_step);
            }

            // the gpu takes the whole state from the cpu copy
            for (const CarRainTexelGpu& change : texels_pending)
            {
                pending_slot[change.texel] = -1;
            }
            texels_pending.clear();
        }

        // the passes and the gpu walk every slot up to the last live drop, once the slots are mostly empty the drops at the end
        // move down into the free ones, the dirt they carry follows them as a merge into an empty drop
        void compact()
        {
            uint32_t live = 0;
            for (const drop& d : drops)
            {
                live += d.mass > 0.0f ? 1 : 0;
            }

            if (drops.size() > 2 * live + 1024)
            {
                SP_PROFILE_CPU_START("car_rain_compact");
                uint32_t low  = 0;
                uint32_t high = static_cast<uint32_t>(drops.size());
                for (;;)
                {
                    while (low < high && drops[low].mass > 0.0f)
                    {
                        low++;
                    }
                    while (high > low && drops[high - 1].mass <= 0.0f)
                    {
                        high--;
                    }
                    if (low + 1 >= high)
                        break;

                    const uint32_t from = high - 1;
                    drops[low]          = drops[from];
                    drops[from].mass    = 0.0f;
                    if (occupant[drops[low].texel] == static_cast<int32_t>(from))
                    {
                        occupant[drops[low].texel] = static_cast<int32_t>(low);
                    }
                    wash(CarRain::WashKind::Merge, low, drops[low].texel, from);
                }
                drops.resize(live);
                drops_free.clear();
                SP_PROFILE_CPU_END();
                return;
            }

            while (!drops.empty() && drops.back().mass <= 0.0f)
            {
                drops.pop_back();
            }
        }

        void build_gpu()
        {
            SP_PROFILE_CPU();

            drops_gpu.resize(drops.size());
            auto pack = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const drop& d     = drops[i];
                    CarRainDropGpu& g = drops_gpu[i];
                    if (d.mass <= 0.0f)
                    {
                        g.radius = 0.0f;
                        continue;
                    }

                    const uint32_t axis = d.face / 2;
                    const face_rect& r  = faces[d.face];
                    g.u      = static_cast<float>(r.x) + (get(d.position, axis_u(axis)) - get(box_min, axis_u(axis))) / texel_size + 1.0f;
                    g.v      = static_cast<float>(r.y) + (get(d.position, axis_v(axis)) - get(box_min, axis_v(axis))) / texel_size + 1.0f;
                    g.radius = radius_of(d.mass);
                    g.seed   = d.seed;
                    g.lean_x = d.lean.x;
                    g.lean_y = d.lean.y;
                    g.lean_z = d.lean.z;
                    g.speed  = d.velocity.Length();
                }
            };
            if (!drops.empty())
            {
                ThreadPool::ParallelLoop(pack, static_cast<uint32_t>(drops.size()));
            }

            // hand this frame's micro water changes over, what does not fit waits for the next frame
            texels_frame.clear();
            const size_t count = min(texels_pending.size(), static_cast<size_t>(CarRain::texels_max));
            texels_frame.assign(texels_pending.begin(), texels_pending.begin() + count);
            for (const CarRainTexelGpu& change : texels_frame)
            {
                pending_slot[change.texel] = -1;
            }
            texels_pending.erase(texels_pending.begin(), texels_pending.begin() + count);
            for (size_t i = 0; i < texels_pending.size(); i++)
            {
                pending_slot[texels_pending[i].texel] = static_cast<int32_t>(i);
            }
        }
    }

    void CarRain::PrepareAtlas(const Car* car)
    {
        // There is one resident atlas. Publish the dry surface during boot,
        // but wait for the actual weather at first use before simulating rain.
        if (!car || baked_root || prepared_root_id)
            return;

        Entity* root = car->GetRootEntity();
        Entity* body = car->GetBodyEntity();
        if (root && body && bake(root, body))
        {
            prepared_root_id = root->GetObjectId();
            state_version++;
        }
        else
        {
            Clear();
        }
    }

    void CarRain::Tick(const Car* car, const Conditions& conditions, float delta_time)
    {
        SP_PROFILE_CPU();

        texels_frame.clear();
        washes.clear();
        Entity* root = car ? car->GetRootEntity() : nullptr;
        Entity* body = car ? car->GetBodyEntity() : nullptr;
        if (!root || !body)
        {
            active = false;
            return;
        }

        const bool same_body = body->GetObjectId() == atlas_body_id;
        if (root != baked_root || !same_body)
        {
            const bool prepared = same_body && prepared_root_id == root->GetObjectId();
            if (!prepared && !bake(root, body))
            {
                // A model still being attached must retry on the next tick.
                Clear();
                return;
            }
            prepared_root_id = 0;
            baked_root = root;
            prewarm(conditions);
            washes.clear();
            if (!prepared || conditions.rain > 0.0f)
                state_version++;
        }

        active = true;
        if (delta_time > 0.0f)
        {
            const uint32_t steps = max(1u, static_cast<uint32_t>(ceilf(delta_time / step_max)));
            for (uint32_t i = 0; i < steps; i++)
            {
                step(conditions, delta_time / static_cast<float>(steps));
            }
        }
        compact();
        build_gpu();
    }

    void CarRain::Dry()
    {
        // Both the shader and the simulation age micro droplets against this clock.
        // Expire them together without rebaking the car or invalidating its dirt.
        clock += micro_life + 1.0f;
        humidity = humidity_dry;
        for (const drop& d : drops)
        {
            if (d.mass > 0.0f)
                occupant[d.texel] = -1;
        }
        for (const CarRainTexelGpu& change : texels_pending)
            pending_slot[change.texel] = -1;
        drops.clear();
        drops_free.clear();
        drops_gpu.clear();
        texels_pending.clear();
        texels_frame.clear();
        washes.clear();
    }

    void CarRain::Clear()
    {
        atlas_body_id = 0;
        prepared_root_id = 0;
        baked_root = nullptr;
        active     = false;
        drops.clear();
        drops_free.clear();
        drops_gpu.clear();
        texels_pending.clear();
        texels_frame.clear();
        washes.clear();
        surface.clear();
        height.clear();
        texel_info.clear();
        face_texels.clear();
        shelter.clear();
        convexity.clear();
        snag.clear();
        micro.clear();
        occupant.clear();
        pending_slot.clear();
        atlas_w = 0;
        atlas_h = 0;
    }

    bool CarRain::IsActive()
    {
        return active && atlas_w > 0;
    }

    uint32_t CarRain::GetVersion()
    {
        return state_version;
    }

    uint32_t CarRain::GetAtlasWidth()
    {
        return atlas_w;
    }

    uint32_t CarRain::GetAtlasHeight()
    {
        return atlas_h;
    }

    float CarRain::GetTexelSize()
    {
        return texel_size;
    }

    Vector3 CarRain::GetBoxMin()
    {
        return box_min;
    }

    Vector4 CarRain::GetFaceRect(uint32_t face)
    {
        const face_rect& r = faces[min(face, 5u)];
        return Vector4(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w), static_cast<float>(r.h));
    }

    const vector<float>& CarRain::GetSurface()
    {
        return surface;
    }

    const vector<float>& CarRain::GetMicro()
    {
        return micro;
    }

    float CarRain::GetClock()
    {
        return clock;
    }

    float CarRain::GetMicroLife()
    {
        return micro_life;
    }

    float CarRain::GetResidueMass()
    {
        return residue_mg();
    }

    const vector<CarRainDropGpu>& CarRain::GetDrops()
    {
        return drops_gpu;
    }

    const vector<CarRainTexelGpu>& CarRain::GetTexels()
    {
        return texels_frame;
    }

    const vector<CarRain::Wash>& CarRain::GetWashes()
    {
        return washes;
    }

    Entity* CarRain::GetBakedRoot()
    {
        return atlas_w > 0 ? baked_root : nullptr;
    }

    uint64_t CarRain::GetBakedBodyId()
    {
        return atlas_body_id;
    }

    uint32_t CarRain::GetTexelCount()
    {
        return atlas_w * atlas_h;
    }

    const vector<uint32_t>& CarRain::GetPaintTexels()
    {
        return face_texels;
    }

    Vector3 CarRain::GetBoxMax()
    {
        return box_max;
    }

    Vector3 CarRain::GetTexelNormal(uint32_t texel)
    {
        return texel < texel_info.size() ? info_normal(texel_info[texel]) : Vector3::Up;
    }

    Vector3 CarRain::GetTexelPoint(uint32_t texel)
    {
        return texel < height.size() ? texel_position(texel, face_at(texel), 0.5f, 0.5f) : Vector3::Zero;
    }

    float CarRain::GetTexelShelter(uint32_t texel)
    {
        return texel < shelter.size() ? static_cast<float>(shelter[texel]) / 255.0f : 0.0f;
    }

    float CarRain::GetTexelConvexity(uint32_t texel)
    {
        return texel < convexity.size() ? static_cast<float>(convexity[texel]) / 255.0f : 0.0f;
    }

    void CarRain::SetTexelSnag(uint32_t texel, float value)
    {
        if (texel < snag.size())
        {
            snag[texel] = static_cast<uint8_t>(clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }

    bool CarRain::FindTexel(const Vector3& point, const Vector3& normal, float tolerance, uint32_t& texel)
    {
        if (atlas_w == 0)
            return false;

        uint8_t face = face_of(normal);
        Vector3 p    = point;
        Vector3 projected_normal;
        if (!project(face, p, texel, projected_normal, tolerance))
            return false;

        return (p - point).LengthSquared() <= tolerance * tolerance;
    }
}
