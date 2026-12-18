/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ======================
#include "pch.h"
#include "car_rain.h"
#include "car.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/components/render.h"
#include "../geometry/mesh.h"
#include "../geometry/generated_cache.h"
#include "../core/thread_pool.h"
#include "../profiling/profiler.h"
#include "car_presets.h"
#include <array>
#include <vector>
#include <cfloat>
#include <algorithm>
#include <bit>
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
        constexpr float residue_depth      = 5.0e-6f; // metres of water a sliding drop leaves on the paint
        constexpr float micro_life         = 900.0f;  // seconds on the evaporation clock
        constexpr float micro_radius       = 1.5e-4f; // metres, sets evaporation in moving air

        // atlas
        constexpr float surface_none   = 1.0e30f;
        constexpr float texel_size_min = 0.004f;
        constexpr uint32_t texels_cap  = 4000000;
        constexpr uint32_t atlas_max   = 4096;
        static_assert(texels_cap <= (1u << 24)); // paint entries reserve the high byte for the face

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
            kind_other = 2, // paint that belongs to another map, a drop walking onto it changes map
            kind_windshield = 3 // owning face, reachable by the blades
        };

        struct face_rect
        {
            uint32_t x = 0;
            uint32_t y = 0;
            uint32_t w = 0;
            uint32_t h = 0;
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
        vector<uint32_t> geometry;    // height and packed normal, kind, shelter and convexity per texel
        vector<uint32_t> paint;       // face id and texel for GPU impacts
        uint32_t windshield_count = 0;

        struct BladeTip
        {
            uint64_t id = 0;
            Vector3 offset;

            bool Sample(Vector3& p) const
            {
                // Accumulate in chassis space to retain sub-millimetre motion
                // near reversal even far from the world origin.
                Entity* node = World::GetEntityById(id);
                p = offset;
                while (node && node != baked_root)
                {
                    if (!node->GetActive())
                        return false;
                    p = p * node->GetLocalMatrix();
                    node = node->GetParent();
                }
                return node == baked_root && p.IsFinite();
            }
        };
        struct BladeBinding
        {
            BladeTip inner, outer;
        };
        array<BladeBinding, SurfaceWater::wipers_max> blades{};

        // A multi-material arm can have generated mesh leaves with the same
        // names as its articulated joints. Prefer the joint in that case.
        Entity* blade_tip(Entity* arm, const string& name)
        {
            if (!arm || name.empty())
                return nullptr;
            vector<Entity*> parts;
            arm->GetDescendants(&parts);
            Entity* leaf = nullptr;
            for (Entity* part : parts)
            {
                if (part->GetObjectName() != name)
                    continue;
                if (part->HasChildren())
                    return part;
                leaf = part;
            }
            return leaf;
        }

        CarRain::Conditions weather;
        float elapsed      = 0.0f;
        float clock        = 10000.0f; // a texel stamped at 0 has long dried
        float humidity     = humidity_dry;
        bool active        = false;
        uint32_t reset_id  = 0;
        bool prewarm       = false;

        float height_at(uint32_t texel)
        {
            return bit_cast<float>(geometry[texel * 2]);
        }

        uint32_t info_at(uint32_t texel)
        {
            return geometry[texel * 2 + 1];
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

        uint8_t face_of(const Vector3& n)
        {
            const float ax = fabsf(n.x);
            const float ay = fabsf(n.y);
            const float az = fabsf(n.z);
            const uint32_t axis = ax > ay ? (ax > az ? 0 : 2) : (ay > az ? 1 : 2);
            return static_cast<uint8_t>(axis * 2 + (get(n, axis) < 0.0f ? 1 : 0));
        }

        float residue_mg()
        {
            return residue_depth * water_density * texel_size * texel_size * 1.0e6f;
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
            const float reach      = max(2.0f, shelter_reach / texel_size);
            const float edge_reach = max(1.5f, convexity_reach / texel_size);
            const float edge_m     = edge_reach * texel_size;
            array<float, shelter_steps> distances;
            for (uint32_t s = 0; s < shelter_steps; ++s)
                distances[s] = powf(reach, static_cast<float>(s + 1) / static_cast<float>(shelter_steps));
            vector<float> raw_shelter(texel_count, 0.0f);
            vector<float> raw_convexity(texel_count, 0.0f);
            auto walk = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const uint32_t texel = paint[i] & 0xffffffu;
                    const uint32_t face  = paint[i] >> 24;
                    const uint32_t axis  = face / 2;
                    const float sign     = (face & 1) ? -1.0f : 1.0f;
                    const face_rect& r   = faces[face];
                    const float x        = static_cast<float>(texel % atlas_w - r.x) + 0.5f;
                    const float y        = static_cast<float>(texel / atlas_w - r.y) + 0.5f;
                    const Vector3 n      = info_normal(info_at(texel));
                    const float nu       = get(n, axis_u(axis));
                    const float nv       = get(n, axis_v(axis));
                    const float na       = max(fabsf(get(n, axis)), 0.2f);
                    const float k0       = sign * height_at(texel);
                    const float turn     = static_cast<float>(hash(texel, 0x5bd1e995u) & 0xffff) / 65535.0f;

                    auto sample = [&](float sx, float sy, float& key)
                    {
                        if (sx < 0.0f || sy < 0.0f || sx >= static_cast<float>(r.w) || sy >= static_cast<float>(r.h))
                            return false;
                        const uint32_t t = (r.y + static_cast<uint32_t>(sy)) * atlas_w + r.x + static_cast<uint32_t>(sx);
                        if (height_at(t) == surface_none)
                            return false;
                        key = sign * height_at(t);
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
                            for (const float distance : distances)
                            {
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
            ThreadPool::ParallelLoop(walk, static_cast<uint32_t>(paint.size()));

            // the jittered directions leave a grain, an average over the paint of the same map smooths it
            auto smooth = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const uint32_t texel = paint[i] & 0xffffffu;
                    const face_rect& r   = faces[paint[i] >> 24];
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
                            // Read the immutable surface map. Other workers are
                            // already packing their texels into geometry.
                            if (surface[t] == surface_none)
                                continue;
                            sum_shelter   += raw_shelter[t];
                            sum_convexity += raw_convexity[t];
                            weight        += 1.0f;
                        }
                    }
                    weight = max(weight, 1.0f);
                    const uint32_t shade = static_cast<uint32_t>(clamp(sum_shelter / weight, 0.0f, 1.0f) * 7.0f + 0.5f);
                    const uint32_t edge  = static_cast<uint32_t>(clamp(sum_convexity / weight, 0.0f, 1.0f) * 7.0f + 0.5f);
                    geometry[texel * 2 + 1] |= (shade << 26) | (edge << 29);
                }
            };
            ThreadPool::ParallelLoop(smooth, static_cast<uint32_t>(paint.size()));
        }

        void index_windshield()
        {
            // Keep one impact list. A wipe dispatch only visits its glass prefix.
            auto end = partition(paint.begin(), paint.end(), [](uint32_t entry)
            {
                return ((info_at(entry & 0xffffffu) >> 24) & 3u) == kind_windshield;
            });
            windshield_count = static_cast<uint32_t>(end - paint.begin());
        }

        bool bake(const Car* car, bool preparing = false)
        {
            SP_PROFILE_CPU();

            Entity* root = car->GetRootEntity();
            Entity* body = car->GetBodyEntity();
            Entity* pane = nullptr;
            vector<Entity*> arms;
            blades = {};
            const car::car_definition* definition = car->GetDefinition();
            if (definition)
            {
                for (const auto& wiper : definition->wipers)
                {
                    Entity* glass = body->GetDescendantByName(wiper.glass);
                    Entity* arm = body->GetDescendantByName(wiper.arm);
                    Entity* inner = blade_tip(arm, wiper.inner);
                    Entity* outer = blade_tip(arm, wiper.outer);
                    if (!glass || !inner || !outer || (pane && pane != glass) || arms.size() >= blades.size() ||
                        find(arms.begin(), arms.end(), arm) != arms.end())
                    {
                        SP_LOG_WARNING("Invalid windshield wiper '%s' on %s", wiper.arm.c_str(), definition->name.c_str());
                        continue;
                    }
                    pane = glass;
                    BladeBinding& blade = blades[arms.size()];
                    blade.inner = { inner->GetObjectId(), Vector3(wiper.inner_offset[0], wiper.inner_offset[1], wiper.inner_offset[2]) };
                    blade.outer = { outer->GetObjectId(), Vector3(wiper.outer_offset[0], wiper.outer_offset[1], wiper.outer_offset[2]) };
                    arms.push_back(arm);
                }
            }

            // A model swap keeps the physics root. Walk the new body directly, even
            // before the world's render list refreshes. Wheels are separate siblings.
            vector<Entity*> parts = { body };
            body->GetDescendants(&parts);
            const Vector3 root_position   = root->GetPosition();
            const Quaternion root_inverse = root->GetRotation().Inverse();
            vector<Vector3> positions;
            vector<Vector3> normals;
            vector<uint32_t> indices;
            vector<uint8_t> windshield;
            vector<uint32_t> mesh_indices;
            vector<RHI_Vertex_PosTexNorTan> mesh_vertices;
            for (Entity* entity : parts)
            {
                if (!entity || !entity->GetActive())
                    continue;

                Render* render = entity->GetComponent<Render>();
                if (!render || !render->GetMesh() || render->HasInstancing())
                    continue;

                // Baking the arm at park would leave a permanent dam across the pane.
                if (any_of(arms.begin(), arms.end(), [entity](Entity* arm) { return entity == arm || entity->IsDescendantOf(arm); }))
                    continue;
                render->GetMesh()->GetGeometry(render->GetSubMeshIndex(), &mesh_indices, &mesh_vertices);
                if (pane)
                {
                    const bool glass = entity == pane || entity->IsDescendantOf(pane);
                    windshield.insert(windshield.end(), mesh_vertices.size(), glass ? 1u : 0u);
                }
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

            const uint32_t texel_count = atlas_w * atlas_h;
            // Only the authored pose is stable across launches. Never generate
            // cache files from the moving parts of a live vehicle.
            generated_cache::Hash key;
            filesystem::path path;
            if (preparing)
            {
                key.Add(pane ? 2u : 1u); // preserve existing bakes for cars without a blade
                key.Add(atlas_w);
                key.Add(atlas_h);
                key.Add(texel_size);
                key.Add(generated_cache::HashBytes(positions.data(), positions.size() * sizeof(Vector3)));
                key.Add(generated_cache::HashBytes(normals.data(), normals.size() * sizeof(Vector3)));
                key.Add(generated_cache::HashBytes(indices.data(), indices.size() * sizeof(uint32_t)));
                if (pane)
                    key.Add(generated_cache::HashBytes(windshield.data(), windshield.size()));
                path = generated_cache::Path(World::GetResourceDirectory(), "car_surface", key.value);
                if (generated_cache::Load(path, key.value, geometry) && geometry.size() == texel_count * 2)
                {
                    // Rebuild the sparse list in the original face-major order.
                    surface.assign(texel_count, surface_none);
                    paint.clear();
                    for (uint32_t f = 0; f < faces.size(); ++f)
                    {
                        const face_rect& r = faces[f];
                        for (uint32_t y = r.y; y < r.y + r.h; ++y)
                        {
                            for (uint32_t x = r.x; x < r.x + r.w; ++x)
                            {
                                const uint32_t texel = y * atlas_w + x;
                                if (((info_at(texel) >> 24) & 1u) == 0u) continue;
                                surface[texel] = height_at(texel);
                                paint.push_back((f << 24) | texel);
                            }
                        }
                    }
                    if (!paint.empty())
                    {
                        index_windshield();
                        ++state_version;
                        atlas_body_id = body->GetObjectId();
                        return true;
                    }
                }
            }

            // software raster, each map keeps the paint furthest out along its axis and side
            vector<float> best(texel_count, -FLT_MAX);
            vector<uint8_t> best_kind(texel_count);
            vector<Vector3> best_normal(texel_count, Vector3::Zero);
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
                        best_kind[texel] = pane && windshield[i0] ? kind_windshield : kind_face;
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
            geometry.resize(texel_count * 2);
            for (uint32_t t = 0; t < texel_count; ++t)
            {
                geometry[t * 2]     = bit_cast<uint32_t>(surface_none);
                geometry[t * 2 + 1] = kind_empty;
            }
            paint.clear();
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
                        geometry[texel * 2]     = bit_cast<uint32_t>(best[texel] * sign);
                        geometry[texel * 2 + 1] = pack_info(n, own ? best_kind[texel] : kind_other);
                        if (own)
                        {
                            surface[texel] = height_at(texel);
                            paint.push_back((f << 24) | texel);
                        }
                    }
                }
            }

            if (paint.empty())
                return false;
            bake_shape();
            index_windshield();
            if (preparing) generated_cache::Save(path, key.value, geometry);

            state_version++;
            atlas_body_id = body->GetObjectId();

            SP_LOG_INFO("car rain, %zu triangles baked into a %ux%u atlas of %.1f mm texels, %zu of them paint", indices.size() / 3, atlas_w, atlas_h, texel_size * 1000.0f, paint.size());
            return true;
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
        if (root && body && bake(car, true))
        {
            prepared_root_id = root->GetObjectId();
        }
        else
        {
            Clear();
        }
    }

    void CarRain::Tick(const Car* car, const Conditions& conditions, float delta_time)
    {
        SP_PROFILE_CPU();

        elapsed = 0.0f;
        Entity* root = car ? car->GetRootEntity() : nullptr;
        Entity* body = car ? car->GetBodyEntity() : nullptr;
        if (!root || !body)
        {
            active = false;
            return;
        }

        const bool same_body = body->GetObjectId() == atlas_body_id;
        if (!active || root != baked_root || !same_body)
        {
            const bool resident = same_body && (root == baked_root || prepared_root_id == root->GetObjectId());
            if (!resident && !bake(car))
            {
                // A model still being attached must retry on the next tick.
                Clear();
                return;
            }
            prepared_root_id = 0;
            baked_root = root;
            active = true;
            ++reset_id;
            prewarm = conditions.rain > 0.0f;
            humidity = prewarm ? humidity_rain : humidity_dry;
        }

        weather = conditions;
        elapsed = max(0.0f, delta_time);
        humidity = humidity_step(humidity, weather.rain > 0.0f && weather.exposure > 0.0f, elapsed);
        const float speed = (weather.wind - weather.velocity).Length();
        clock += elapsed * ((1.0f - humidity) / (1.0f - humidity_rain)) * ventilation(speed * boundary_layer, micro_radius);
    }

    void CarRain::FillSurfaceWater(SurfaceWater& water)
    {
        water.active       = IsActive();
        water.version      = state_version;
        water.width        = atlas_w;
        water.height       = atlas_h;
        water.texel_size   = texel_size;
        water.box_min      = box_min;
        water.clock        = clock;
        water.micro_life   = micro_life;
        water.residue_mass = residue_mg();
        water.surface      = surface;
        water.geometry     = geometry;
        water.paint        = paint;
        water.windshield_count = water.active ? windshield_count : 0;
        for (size_t i = 0; i < blades.size(); ++i)
        {
            const BladeBinding& blade = blades[i];
            SurfaceWiper& wiper = water.wipers[i];
            wiper.active = water.windshield_count && blade.inner.id &&
                blade.inner.Sample(wiper.start) && blade.outer.Sample(wiper.end) &&
                Vector3::DistanceSquared(wiper.start, wiper.end) > 1e-6f;
        }
        for (uint32_t face = 0; face < faces.size(); ++face)
        {
            const face_rect& r = faces[face];
            water.faces[face] = Vector4(static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w), static_cast<float>(r.h));
        }

        water.specific   = weather.gravity - weather.acceleration;
        water.air        = weather.wind - weather.velocity;
        water.gravity    = weather.gravity;
        water.rain       = weather.rain;
        water.exposure   = weather.exposure;
        water.dryness    = 1.0f - humidity;
        water.delta_time = elapsed;
        water.reset      = reset_id;
        water.prewarm    = prewarm;
    }

    void CarRain::Dry()
    {
        // Clear the GPU simulation independently of the immutable atlas and its dirt.
        ++reset_id;
        prewarm = false;
        humidity = humidity_dry;
        elapsed = 0.0f;
    }

    void CarRain::Clear()
    {
        atlas_body_id = 0;
        prepared_root_id = 0;
        baked_root = nullptr;
        active = false;
        prewarm = false;
        weather = {};
        elapsed = 0.0f;
        surface.clear();
        geometry.clear();
        paint.clear();
        blades = {};
        windshield_count = 0;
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

    Entity* CarRain::GetBakedRoot()
    {
        return atlas_w > 0 ? baked_root : nullptr;
    }

    uint64_t CarRain::GetBakedBodyId()
    {
        return atlas_body_id;
    }
}
