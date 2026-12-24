/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================
#include "pch.h"
#include "strand_hair.h"
#include "../core/thread_pool.h"
#include "../geometry/mesh.h"
#include "../math/bounding_box.h"
#include "../math/vector2.h"
#include "../profiling/profiler.h"
#include "../rendering/materials/color.h"
#include "../rendering/resources/geometry_buffer.h"
#include "../rendering/materials/material.h"
#include "../rhi/texture.h"
#include "../world/entity.h"
#include "../world/environment/environment.h"
#include "../world/world.h"
#include "../world/components/camera.h"
#include "../world/components/render.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <numeric>
#include <unordered_map>
//===================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr uint32_t k_max_guides  = 400;
        constexpr uint32_t k_max_strands = 48000;
        constexpr float    k_two_pi      = 6.28318530718f;

        inline float smoothstep_f(float e0, float e1, float x)
        {
            const float denom = e1 - e0;
            const float t = fabsf(denom) > 1e-6f ? clamp((x - e0) / denom, 0.0f, 1.0f) : (x >= e1 ? 1.0f : 0.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        inline uint32_t hash_u32(uint32_t x)
        {
            x ^= x >> 16;
            x *= 0x7feb352du;
            x ^= x >> 15;
            x *= 0x846ca68bu;
            x ^= x >> 16;
            return x;
        }

        inline float hash01(uint32_t seed)
        {
            return static_cast<float>(hash_u32(seed) & 0x00FFFFFFu) / 16777215.0f;
        }

        // Fast affine row-basis extracted once per frame (avoids 4x4 SIMD transpose & perspective divide per vertex)
        struct FastAffine
        {
            Vector3 rx, ry, rz, tr;

            static FastAffine FromMatrix(const Matrix& m)
            {
                FastAffine a;
                a.rx = Vector3(m.m00, m.m01, m.m02);
                a.ry = Vector3(m.m10, m.m11, m.m12);
                a.rz = Vector3(m.m20, m.m21, m.m22);
                a.tr = Vector3(m.m30, m.m31, m.m32);
                return a;
            }

            inline Vector3 Point(const Vector3& p) const
            {
                return Vector3(
                    rx.x * p.x + ry.x * p.y + rz.x * p.z + tr.x,
                    rx.y * p.x + ry.y * p.y + rz.y * p.z + tr.y,
                    rx.z * p.x + ry.z * p.y + rz.z * p.z + tr.z
                );
            }

            inline Vector3 Dir(const Vector3& v) const
            {
                return Vector3(
                    rx.x * v.x + ry.x * v.y + rz.x * v.z,
                    rx.y * v.x + ry.y * v.y + rz.y * v.z,
                    rx.z * v.x + ry.z * v.y + rz.z * v.z
                );
            }
        };

        // Trig-free octahedral projection of a unit vector (ax, ay, az) -> (ox, oz) in [0, 1]^2
        inline void encode_octahedral(float ax, float ay, float az, float& out_u, float& out_v)
        {
            const float l1 = fabsf(ax) + fabsf(ay) + fabsf(az);
            const float inv_l1 = l1 > 1e-6f ? (1.0f / l1) : 1.0f;
            float ox = ax * inv_l1;
            float oz = az * inv_l1;
            if (ay < 0.0f)
            {
                const float tx = (1.0f - fabsf(oz)) * (ox >= 0.0f ? 1.0f : -1.0f);
                const float tz = (1.0f - fabsf(ox)) * (oz >= 0.0f ? 1.0f : -1.0f);
                ox = tx;
                oz = tz;
            }
            out_u = ox * 0.5f + 0.5f;
            out_v = oz * 0.5f + 0.5f;
        }

        // Each of the eight atlas bands contains four pigment columns:
        // - Columns 0..2: solid opaque main scalp fibers (alpha=255 along shaft >= 0.72 stochastic floor = 0 flicker, soft tip taper v>0.84)
        // - Column 3: delicate feathered baby-hair / temple-sideburn fade fiber (soft cross-fiber & length alpha -> seamless skin transition)
        void generate_strand_texture_rgba(vector<uint8_t>& out_bytes, uint32_t width, uint32_t height)
        {
            out_bytes.resize(static_cast<size_t>(width) * height * 4);

            // Subtle per-fiber tonal variation (neutral sRGB around ~0.90 so linear Material::SetColor drives exact hair hues)
            const float col_rgb[4][3] =
            {
                { 0.70f, 0.68f, 0.66f }, // deeper shadow fiber
                { 0.92f, 0.90f, 0.88f }, // core fiber
                { 1.00f, 0.98f, 0.95f }, // warm highlight fiber
                { 0.90f, 0.88f, 0.86f }  // soft translucent temple/sideburn/hairline baby hair
            };

            auto to_u8 = [](float v) -> uint8_t
            {
                return static_cast<uint8_t>(clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            };

            for (uint32_t y = 0; y < height; ++y)
            {
                const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height); // 0 = root, 1 = tip

                // Natural root depth without crushing short temple/hairline strands to pitch black
                const float root_shade = 0.66f + 0.34f * smoothstep_f(0.0f, 0.67f, v);

                for (uint32_t x = 0; x < width; ++x)
                {
                    const float u_global = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
                    const uint32_t tile  = min<uint32_t>(31u, static_cast<uint32_t>(u_global * 32.0f));
                    const uint32_t col   = tile % 4;
                    const float shadow   = 1.0f - 0.38f * static_cast<float>(tile / 4) / 7.0f;
                    const float u_local  = clamp(u_global * 32.0f - static_cast<float>(tile), 0.0f, 1.0f);

                    const float edge_dist  = fabsf(u_local - 0.5f) * 2.0f;
                    const float fiber_wave = 0.5f + 0.5f * cosf((u_local * 2.0f + 0.08f * sinf(v * k_two_pi + static_cast<float>(col) * 1.7f)) * k_two_pi);
                    const float core_shade = 0.88f + 0.12f * fiber_wave;
                    const float cyl_shade  = 0.86f + 0.14f * sqrtf(max(0.0f, 1.0f - edge_dist * edge_dist));

                    const float shade = root_shade * core_shade * cyl_shade * shadow;
                    const float r     = col_rgb[col][0] * shade;
                    const float g     = col_rgb[col][1] * shade;
                    const float b     = col_rgb[col][2] * shade;

                    float alpha = 1.0f;
                    if (col == 3u)
                    {
                        // Soft feathered hairline / sideburn-edge fiber (~76% max stochastic core tapering smoothly at edges & tips)
                        const float u_soft   = expf(-edge_dist * edge_dist * 1.55f);
                        const float root_in  = smoothstep_f(0.0f, 0.18f, v);
                        const float tip_out  = 1.0f - smoothstep_f(0.50f, 1.0f, v);
                        alpha = 0.56f * u_soft * root_in * tip_out;
                    }
                    else
                    {
                        // Solid core shaft (>= 0.72 stochastic ceiling -> 100% flicker-free) with delicate tapered tip fade
                        const float tip_fade = 1.0f - smoothstep_f(0.67f, 1.0f, v);
                        const float root_fade = 0.08f + 0.92f * smoothstep_f(0.0f, 0.32f, v);
                        alpha = root_fade * tip_fade * (1.0f - 0.65f * smoothstep_f(0.40f, 1.0f, edge_dist));
                    }

                    const size_t idx = (static_cast<size_t>(y) * width + x) * 4;
                    out_bytes[idx + 0] = to_u8(r);
                    out_bytes[idx + 1] = to_u8(g);
                    out_bytes[idx + 2] = to_u8(b);
                    out_bytes[idx + 3] = to_u8(alpha);
                }
            }
        }

        // Generates a dedicated 256x256 sRGB RGBA8 feathered eyebrow fiber texture:
        // Calibrated to Spartan's stochastic get_hair_alpha_threshold [0.018, 0.72] so NO single brow hair is 100% opaque ink:
        // - Columns 0..1: natural brow spine & body (~65% / ~46% opacity) stacking softly while letting skin warmth breathe through
        // - Columns 2..3: delicate wispy border, inner-head & outer-perimeter vellus hairs (~28% / ~16% opacity)
        void generate_brow_texture_rgba(vector<uint8_t>& out_bytes, uint32_t width, uint32_t height)
        {
            out_bytes.resize(static_cast<size_t>(width) * height * 4);

            const float col_rgb[4][3] =
            {
                { 0.90f, 0.87f, 0.84f }, // core spine hair
                { 0.96f, 0.93f, 0.89f }, // mid body hair
                { 1.00f, 0.96f, 0.92f }, // soft inner / border hair
                { 1.00f, 0.97f, 0.93f }  // wispy vellus perimeter hair
            };
            const float col_peak_alpha[4] = { 0.84f, 0.64f, 0.32f, 0.14f };

            auto to_u8 = [](float v) -> uint8_t
            {
                return static_cast<uint8_t>(clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            };

            for (uint32_t y = 0; y < height; ++y)
            {
                const float v        = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
                const float root_in  = smoothstep_f(0.0f, 0.22f, v);
                const float tip_out  = 1.0f - smoothstep_f(0.56f, 1.0f, v);
                const float len_env  = root_in * tip_out;
                const float v_shade  = 0.92f + 0.08f * smoothstep_f(0.0f, 0.45f, v);

                for (uint32_t x = 0; x < width; ++x)
                {
                    const float u_global = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
                    const uint32_t col   = min<uint32_t>(3u, static_cast<uint32_t>(u_global * 4.0f));
                    const float u_local  = clamp((u_global - static_cast<float>(col) * 0.25f) * 4.0f, 0.0f, 1.0f);

                    const float edge_dist = fabsf(u_local - 0.5f) * 2.0f;
                    const float u_soft    = expf(-edge_dist * edge_dist * 1.65f);
                    const float cyl_shade = 0.90f + 0.10f * sqrtf(max(0.0f, 1.0f - edge_dist * edge_dist));
                    const float shade     = v_shade * cyl_shade;
                    const float alpha     = col_peak_alpha[col] * u_soft * len_env;

                    const size_t idx = (static_cast<size_t>(y) * width + x) * 4;
                    out_bytes[idx + 0] = to_u8(col_rgb[col][0] * shade);
                    out_bytes[idx + 1] = to_u8(col_rgb[col][1] * shade);
                    out_bytes[idx + 2] = to_u8(col_rgb[col][2] * shade);
                    out_bytes[idx + 3] = to_u8(alpha);
                }
            }
        }

        // A groom sidecar stores one curve per fiber in model bind space.
        // Resolve facial attachments by position, since import reorders vertices.
        struct ScalpCurve { float points[6][3], width; };
        struct FaceCurve { float points[4][3], width, triangle[3][3], weights[3]; };
        struct GroomData
        {
            vector<ScalpCurve> scalp;
            vector<FaceCurve> face;
            uint32_t brows = 0, lashes = 0;
        };

        Vector3 coordinate(const float p[3])
        {
            return Vector3(p[0], p[1], p[2]);
        }

        GroomData read_groom(const string& model)
        {
            if (model.empty())
                return {};

            auto path = filesystem::path(model).replace_extension(".groom");
            ifstream file(path, ios::binary | ios::ate);
            if (!file)
                return {};

            const auto size = file.tellg();
            file.seekg(0);
            struct { char magic[8]; uint32_t scalp, brows, beard, lashes; } header{};
            if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) ||
                memcmp(header.magic, "SPGROOM1", 8) || !header.scalp ||
                header.scalp > 150000 || header.brows > 10000 || header.beard > 80000 || header.lashes > 4000)
                return {};

            const size_t scalp_bytes = header.scalp * sizeof(ScalpCurve);
            const size_t face_bytes = (header.brows + header.beard + header.lashes) * sizeof(FaceCurve);
            if (size != static_cast<streamoff>(sizeof(header) + scalp_bytes + face_bytes))
                return {};

            GroomData result;
            result.scalp.resize(header.scalp);
            result.brows = header.brows;
            result.lashes = header.lashes;
            result.face.resize(header.brows + header.beard + header.lashes);
            if (!file.read(reinterpret_cast<char*>(result.scalp.data()), scalp_bytes) ||
                !file.read(reinterpret_cast<char*>(result.face.data()), face_bytes))
                return {};

            auto valid_point = [](const float (&p)[3])
            {
                return fabsf(p[0]) < 100 && fabsf(p[1]) < 100 && fabsf(p[2]) < 100;
            };
            for (const auto& curve : result.scalp)
            {
                if (!all_of(begin(curve.points), end(curve.points), valid_point) ||
                    !(curve.width >= 0 && curve.width < 0.01f))
                    return {};
            }
            for (const auto& curve : result.face)
            {
                if (!all_of(begin(curve.points), end(curve.points), valid_point) ||
                    !all_of(begin(curve.triangle), end(curve.triangle), valid_point) ||
                    !(curve.width >= 0 && curve.width < 0.01f) ||
                    !(fabsf(curve.weights[0] + curve.weights[1] + curve.weights[2] - 1.0f) < 0.001f) ||
                    !all_of(begin(curve.weights), end(curve.weights), [](float w) { return w >= 0 && w <= 1; }))
                    return {};
            }
            return result;
        }

        struct ExtractedStrip
        {
            Vector3 center_head[StrandHair::k_nodes_per_strand];
            Vector3 side_head[StrandHair::k_nodes_per_strand];
            float   width_root  = 0.004f;
            float   length      = 0.03f;
            Vector3 flow_dir    = Vector3(0.0f, -1.0f, 0.0f);
            bool    is_bang         = false;
            bool    is_sideburn     = false;
            bool    is_outer        = false;
            bool    is_short_side   = false;
            bool    is_fade         = false;
            bool    is_edge_feather = false;
        };

        uint32_t uf_find(vector<uint32_t>& parent, uint32_t x)
        {
            while (parent[x] != x)
            {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        }
    }

    StrandHair::~StrandHair()
    {
        Destroy();
    }

    void StrandHair::Destroy()
    {
        for (Entity* e : m_source_hair_entities)
        {
            if (e)
            {
                e->SetActive(true);
            }
        }
        m_source_hair_entities.clear();

        if (m_strand_entity)
        {
            World::RemoveEntity(m_strand_entity);
            m_strand_entity = nullptr;
            m_strand_render = nullptr;
        }
        if (m_brow_entity)
        {
            World::RemoveEntity(m_brow_entity);
            m_brow_entity = nullptr;
            m_brow_render = nullptr;
        }
        for (Entity* e : m_source_brow_entities)
        {
            if (e)
            {
                e->SetActive(true);
            }
        }
        m_source_brow_entities.clear();

        m_strand_mesh.reset();
        m_brow_mesh.reset();
        m_strand_material.reset();
        m_brow_material.reset();
        m_strand_texture.reset();
        m_brow_texture.reset();
        m_guides.clear();
        m_strands.clear();
        m_face_anchors.clear();
        m_brow_strands.clear();
        m_skin_radii.clear();
        m_neck_colliders.clear();
        m_vertices.clear();
        m_brow_vertices.clear();
        m_global_vertex_offset = 0;
        m_brow_vertex_offset   = 0;
        m_built          = false;
        m_has_sim_state  = false;
        m_has_skin_map   = false;
        m_ribbons_dirty  = true;
        m_brow_dirty     = true;
    }

    void StrandHair::SetEnabled(bool enabled)
    {
        if (m_enabled == enabled)
        {
            return;
        }
        m_enabled = enabled;
        SyncSourceHairVisibility();
    }

    namespace
    {
        Color compute_brow_color(const Vector3& hair_color)
        {
            // Keep brows naturally harmonized & warmly matched to scalp hair (never cold charcoal ink)
            const float luma       = hair_color.x * 0.2126f + hair_color.y * 0.7152f + hair_color.z * 0.0722f;
            const float brow_scale = luma > 0.18f ? 0.64f : 1.18f;
            const float r          = clamp((hair_color.x * 0.90f + luma * 0.10f) * brow_scale * 1.06f, 0.0f, 1.0f);
            const float g          = clamp((hair_color.y * 0.90f + luma * 0.10f) * brow_scale * 1.00f, 0.0f, 1.0f);
            const float b          = clamp((hair_color.z * 0.90f + luma * 0.10f) * brow_scale * 0.94f, 0.0f, 1.0f);
            return Color(r, g, b, 1.0f);
        }

        Vector3 closest_point_on_triangle(const Vector3& p, const Vector3& a, const Vector3& b, const Vector3& c, float& out_wa, float& out_wb, float& out_wc)
        {
            const Vector3 ab = b - a;
            const Vector3 ac = c - a;
            const Vector3 ap = p - a;
            const float d1 = Vector3::Dot(ab, ap);
            const float d2 = Vector3::Dot(ac, ap);
            if (d1 <= 0.0f && d2 <= 0.0f)
            {
                out_wa = 1.0f; out_wb = 0.0f; out_wc = 0.0f;
                return a;
            }

            const Vector3 bp = p - b;
            const float d3 = Vector3::Dot(ab, bp);
            const float d4 = Vector3::Dot(ac, bp);
            if (d3 >= 0.0f && d4 <= d3)
            {
                out_wa = 0.0f; out_wb = 1.0f; out_wc = 0.0f;
                return b;
            }

            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
            {
                const float v = d1 / max(d1 - d3, 1e-12f);
                out_wa = 1.0f - v; out_wb = v; out_wc = 0.0f;
                return a + ab * v;
            }

            const Vector3 cp = p - c;
            const float d5 = Vector3::Dot(ab, cp);
            const float d6 = Vector3::Dot(ac, cp);
            if (d6 >= 0.0f && d5 <= d6)
            {
                out_wa = 0.0f; out_wb = 0.0f; out_wc = 1.0f;
                return c;
            }

            const float vb = d5 * d2 - d1 * d6;
            if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
            {
                const float w = d2 / max(d2 - d6, 1e-12f);
                out_wa = 1.0f - w; out_wb = 0.0f; out_wc = w;
                return a + ac * w;
            }

            const float va = d3 * d6 - d5 * d4;
            if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
            {
                const float w = (d4 - d3) / max((d4 - d3) + (d5 - d6), 1e-12f);
                out_wa = 0.0f; out_wb = 1.0f - w; out_wc = w;
                return b + (c - b) * w;
            }

            const float denom = 1.0f / max(va + vb + vc, 1e-12f);
            out_wb = vb * denom;
            out_wc = vc * denom;
            out_wa = 1.0f - out_wb - out_wc;
            return a + ab * out_wb + ac * out_wc;
        }
    }

    void StrandHair::SetWetness(float wetness)
    {
        const float clamped = clamp(wetness, 0.0f, 1.0f);
        if (fabsf(clamped - m_wetness) > 0.001f)
        {
            m_ribbons_dirty = true;
        }
        m_wetness = clamped;
        if (m_strand_material)
        {
            m_strand_material->SetProperty(MaterialProperty::Clearcoat, 0.24f * m_wetness);
            m_strand_material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.24f - 0.10f * m_wetness);
            m_strand_material->SetProperty(MaterialProperty::Roughness, 0.42f - 0.12f * m_wetness);
        }
    }

    void StrandHair::SetHairColor(const Vector3& linear_color)
    {
        m_hair_color = Vector3(
            clamp(linear_color.x, 0.004f, 0.95f),
            clamp(linear_color.y, 0.003f, 0.95f),
            clamp(linear_color.z, 0.002f, 0.95f)
        );
        if (m_strand_material)
        {
            m_strand_material->SetColor(Color(m_hair_color.x, m_hair_color.y, m_hair_color.z, 1.0f));
        }
        if (m_brow_material)
        {
            m_brow_material->SetColor(compute_brow_color(m_hair_color));
        }
    }

    void StrandHair::SyncSourceHairVisibility()
    {
        const bool show_strands = m_built && m_enabled;
        if (m_strand_entity)
        {
            m_strand_entity->SetActive(show_strands);
        }
        for (Entity* e : m_source_hair_entities)
        {
            if (e)
            {
                e->SetActive(!show_strands);
            }
        }
        const bool show_brows = show_strands && !m_brow_strands.empty();
        if (m_brow_entity)
        {
            m_brow_entity->SetActive(show_brows);
        }
        for (Entity* e : m_source_brow_entities)
        {
            if (e)
            {
                e->SetActive(!show_brows);
            }
        }
    }

    void StrandHair::BuildHeadSkinHeightmap(
        Mesh* source_mesh,
        const vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
        const vector<Render*>& head_skin_renders,
        const Matrix& inv_head_bind,
        const Vector3& eye_mid_bind,
        const Vector3& eye_up_bind,
        float face_scale
    )
    {
        m_skin_radii.assign(static_cast<size_t>(k_skin_oct_res) * k_skin_oct_res, 0.0f);
        m_has_skin_map    = false;
        m_skin_max_radius = 0.11f * face_scale;

        if (!source_mesh || head_skin_renders.empty())
        {
            return;
        }

        const FastAffine inv_aff = FastAffine::FromMatrix(inv_head_bind);
        const vector<uint32_t>& mesh_indices = source_mesh->GetIndices();
        const float min_r = 0.025f * face_scale;
        const float max_r = 0.220f * face_scale;

        vector<float>    radius_sum(m_skin_radii.size(), 0.0f);
        vector<uint32_t> radius_cnt(m_skin_radii.size(), 0u);

        auto splat_point = [&](const Vector3& p_bind)
        {
            const float fy = Vector3::Dot(p_bind - eye_mid_bind, eye_up_bind) / max(face_scale, 0.1f);
            if (fy < -0.155f)
            {
                return;
            }

            const Vector3 p_local = inv_aff.Point(p_bind);
            const Vector3 rel     = p_local - m_head_center_local;
            const float   r       = rel.Length();
            if (r < min_r || r > max_r)
            {
                return;
            }

            const Vector3 dir = rel / r;
            const float ax = Vector3::Dot(dir, m_head_right_local);
            const float ay = clamp(Vector3::Dot(dir, m_head_up_local), -1.0f, 1.0f);
            const float az = Vector3::Dot(dir, m_head_fwd_local);

            // Exclude protruding ears so temple/sideburn collider hugs the true skull surface tightly
            if (fabsf(ax) > 0.74f && ay < 0.12f && az < 0.16f && r > 0.078f * face_scale)
            {
                return;
            }

            float u = 0.0f, v = 0.0f;
            encode_octahedral(ax, ay, az, u, v);
            const int iu = clamp(static_cast<int>(u * static_cast<float>(k_skin_oct_res)), 0, static_cast<int>(k_skin_oct_res) - 1);
            const int iv = clamp(static_cast<int>(v * static_cast<float>(k_skin_oct_res)), 0, static_cast<int>(k_skin_oct_res) - 1);
            const size_t idx = static_cast<size_t>(iv) * k_skin_oct_res + static_cast<size_t>(iu);
            radius_sum[idx] += r;
            radius_cnt[idx] += 1u;
        };

        uint32_t sampled_tris = 0;
        for (Render* render : head_skin_renders)
        {
            if (!render)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= source_mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& range = source_mesh->GetSubMesh(sub_idx).root;
            if (range.vertex_count < 3 || range.vertex_offset + range.vertex_count > bind_vertices.size())
            {
                continue;
            }

            const uint32_t v_off = range.vertex_offset;
            const uint32_t v_cnt = range.vertex_count;
            const uint32_t i_off = range.index_offset;
            const uint32_t i_cnt = range.index_count;

            if (i_cnt >= 3 && i_off + i_cnt <= mesh_indices.size())
            {
                for (uint32_t i = 0; i + 2 < i_cnt; i += 3)
                {
                    const uint32_t ia = mesh_indices[i_off + i + 0];
                    const uint32_t ib = mesh_indices[i_off + i + 1];
                    const uint32_t ic = mesh_indices[i_off + i + 2];
                    if (ia >= v_cnt || ib >= v_cnt || ic >= v_cnt)
                    {
                        continue;
                    }
                    const Vector3 pa = bind_vertices[v_off + ia].get_position();
                    const Vector3 pb = bind_vertices[v_off + ib].get_position();
                    const Vector3 pc = bind_vertices[v_off + ic].get_position();
                    splat_point(pa);
                    splat_point(pb);
                    splat_point(pc);
                    splat_point((pa + pb) * 0.5f);
                    splat_point((pb + pc) * 0.5f);
                    splat_point((pc + pa) * 0.5f);
                    splat_point((pa + pb + pc) * (1.0f / 3.0f));
                    ++sampled_tris;
                }
            }
            else
            {
                for (uint32_t v = 0; v < v_cnt; ++v)
                {
                    splat_point(bind_vertices[v_off + v].get_position());
                }
            }
        }

        if (sampled_tris == 0)
        {
            return;
        }

        // Exact non-bloated skin surface mean per octahedral bin (never bloats empty ear-recess bins!)
        for (size_t i = 0; i < m_skin_radii.size(); ++i)
        {
            if (radius_cnt[i] > 0u)
            {
                m_skin_radii[i] = radius_sum[i] / static_cast<float>(radius_cnt[i]);
            }
        }

        // Fill empty bins smoothly from neighbors
        vector<float> scratch(m_skin_radii.size(), 0.0f);
        for (int pass = 0; pass < 12; ++pass)
        {
            scratch = m_skin_radii;
            bool any_empty = false;
            for (uint32_t iv = 0; iv < k_skin_oct_res; ++iv)
            {
                for (uint32_t iu = 0; iu < k_skin_oct_res; ++iu)
                {
                    const size_t idx = static_cast<size_t>(iv) * k_skin_oct_res + iu;
                    if (m_skin_radii[idx] > 0.0f)
                    {
                        continue;
                    }
                    any_empty = true;
                    float sum = 0.0f;
                    int   cnt = 0;
                    const int du[4] = { -1, 1, 0, 0 };
                    const int dv[4] = { 0, 0, -1, 1 };
                    for (int n = 0; n < 4; ++n)
                    {
                        const int nu = clamp(static_cast<int>(iu) + du[n], 0, static_cast<int>(k_skin_oct_res) - 1);
                        const int nv = clamp(static_cast<int>(iv) + dv[n], 0, static_cast<int>(k_skin_oct_res) - 1);
                        const float v = m_skin_radii[static_cast<size_t>(nv) * k_skin_oct_res + static_cast<size_t>(nu)];
                        if (v > 0.0f)
                        {
                            sum += v;
                            ++cnt;
                        }
                    }
                    if (cnt > 0)
                    {
                        scratch[idx] = sum / static_cast<float>(cnt);
                    }
                }
            }
            m_skin_radii.swap(scratch);
            if (!any_empty)
            {
                break;
            }
        }

        float max_found = 0.08f * face_scale;
        for (float& r : m_skin_radii)
        {
            if (r < 0.03f * face_scale)
            {
                r = 0.075f * face_scale;
            }
            if (r > max_found)
            {
                max_found = r;
            }
        }

        // One gentle true-average smoothing pass (keeps temple/ear recess sleek without bloating resting strands!)
        scratch = m_skin_radii;
        max_found = 0.08f * face_scale;
        for (uint32_t iv = 0; iv < k_skin_oct_res; ++iv)
        {
            for (uint32_t iu = 0; iu < k_skin_oct_res; ++iu)
            {
                const int ul = max<int>(0, static_cast<int>(iu) - 1);
                const int ur = min<int>(static_cast<int>(k_skin_oct_res) - 1, static_cast<int>(iu) + 1);
                const int vd = max<int>(0, static_cast<int>(iv) - 1);
                const int vu = min<int>(static_cast<int>(k_skin_oct_res) - 1, static_cast<int>(iv) + 1);
                const float c = m_skin_radii[static_cast<size_t>(iv) * k_skin_oct_res + iu];
                const float avg = (
                    c * 4.0f +
                    m_skin_radii[static_cast<size_t>(iv) * k_skin_oct_res + static_cast<size_t>(ul)] +
                    m_skin_radii[static_cast<size_t>(iv) * k_skin_oct_res + static_cast<size_t>(ur)] +
                    m_skin_radii[static_cast<size_t>(vd) * k_skin_oct_res + iu] +
                    m_skin_radii[static_cast<size_t>(vu) * k_skin_oct_res + iu]
                ) / 8.0f;
                scratch[static_cast<size_t>(iv) * k_skin_oct_res + iu] = avg;
                if (avg > max_found)
                {
                    max_found = avg;
                }
            }
        }
        m_skin_radii.swap(scratch);
        m_skin_max_radius = max_found;
        m_has_skin_map    = true;
    }

    float StrandHair::SampleHeadSkinRadiusOct(float ax, float ay, float az) const
    {
        float u = 0.0f, v = 0.0f;
        encode_octahedral(ax, ay, az, u, v);

        const float fu = clamp(u * static_cast<float>(k_skin_oct_res) - 0.5f, 0.0f, static_cast<float>(k_skin_oct_res - 1));
        const float fv = clamp(v * static_cast<float>(k_skin_oct_res) - 0.5f, 0.0f, static_cast<float>(k_skin_oct_res - 1));

        const uint32_t u0 = static_cast<uint32_t>(fu);
        const uint32_t v0 = static_cast<uint32_t>(fv);
        const uint32_t u1 = min(u0 + 1u, k_skin_oct_res - 1u);
        const uint32_t v1 = min(v0 + 1u, k_skin_oct_res - 1u);
        const float tu = fu - static_cast<float>(u0);
        const float tv = fv - static_cast<float>(v0);

        const float* row0 = m_skin_radii.data() + static_cast<size_t>(v0) * k_skin_oct_res;
        const float* row1 = m_skin_radii.data() + static_cast<size_t>(v1) * k_skin_oct_res;
        const float r0 = row0[u0] + (row0[u1] - row0[u0]) * tu;
        const float r1 = row1[u0] + (row1[u1] - row1[u0]) * tu;
        return r0 + (r1 - r0) * tv;
    }

    bool StrandHair::PushOutOfHeadLocal(Vector3& p_head, float extra_margin, Vector3* out_normal_head) const
    {
        bool hit = false;

        if (m_has_skin_map)
        {
            const Vector3 rel = p_head - m_head_center_local;
            const float   d2  = rel.LengthSquared();
            const float   max_check = m_skin_max_radius + extra_margin + 0.0040f;
            if (d2 < max_check * max_check && d2 > 1e-10f)
            {
                const float   d   = sqrtf(d2);
                const Vector3 dir = rel * (1.0f / d);
                const float ax = Vector3::Dot(dir, m_head_right_local);
                const float ay = Vector3::Dot(dir, m_head_up_local);
                const float az = Vector3::Dot(dir, m_head_fwd_local);

                // Always respect the true local skull radius at the strand's CURRENT direction (never clamp to rest_r!)
                // so temple/side strands blowing onto the wider forehead/brow glide cleanly OVER the skull.
                const float front_boost = smoothstep_f(0.20f, 0.65f, az) * 0.0014f;
                const float min_r = SampleHeadSkinRadiusOct(ax, ay, az) + extra_margin + front_boost;
                if (d < min_r)
                {
                    p_head = m_head_center_local + dir * min_r;
                    if (out_normal_head)
                    {
                        *out_normal_head = dir;
                    }
                    hit = true;
                }
            }
        }

        for (const HeadColliderSphere& nc : m_neck_colliders)
        {
            const Vector3 to_p = p_head - nc.center_head;
            const float   d2   = to_p.LengthSquared();
            const float   r    = nc.radius + extra_margin;
            if (d2 < r * r && d2 > 1e-10f)
            {
                const Vector3 n = to_p * (1.0f / sqrtf(d2));
                p_head = nc.center_head + n * r;
                if (out_normal_head)
                {
                    *out_normal_head = n;
                }
                hit = true;
            }
        }

        return hit;
    }

    void StrandHair::CreateStrandMaterial()
    {
        if (m_strand_material)
        {
            return;
        }

        static mutex texture_mutex;
        static weak_ptr<RHI_Texture> shared_strand_tex;
        {
            lock_guard<mutex> lock(texture_mutex);
            m_strand_texture = shared_strand_tex.lock();
            if (!m_strand_texture)
            {
                constexpr uint32_t tex_size = 256;
                vector<uint8_t> pixels;
                generate_strand_texture_rgba(pixels, tex_size * 4, tex_size);
                vector<RHI_Texture_Slice> slices(1);
                slices[0].mips.resize(1);
                slices[0].mips[0].bytes.resize(pixels.size());
                memcpy(slices[0].mips[0].bytes.data(), pixels.data(), pixels.size());
                m_strand_texture = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    tex_size * 4,
                    tex_size,
                    1,
                    1,
                    RHI_Format::R8G8B8A8_Unorm,
                    RHI_Texture_Srv | RHI_Texture_Srgb,
                    "strand_hair_fiber_albedo_dark",
                    std::move(slices)
                );
                shared_strand_tex = m_strand_texture;
            }
        }

        m_strand_material = make_shared<Material>();
        m_strand_material->SetPersistent(false);
        m_strand_material->SetResourceName("strand_hair_groom" + string(EXTENSION_MATERIAL));
        m_strand_material->SetColor(Color(m_hair_color.x, m_hair_color.y, m_hair_color.z, 1.0f));
        // Roughness 0.42 + 0.0 Clearcoat delivers natural soft-satin dry hair without plastic glare
        m_strand_material->SetProperty(MaterialProperty::Roughness, 0.42f);
        m_strand_material->SetProperty(MaterialProperty::Metalness, 0.0f);
        m_strand_material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
        m_strand_material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.24f);
        m_strand_material->SetProperty(MaterialProperty::Anisotropic, 1.0f);
        m_strand_material->SetProperty(MaterialProperty::IsHair, 1.0f);
        m_strand_material->SetProperty(MaterialProperty::AlphaCutoff, 0.06f); // core shafts >= 0.72 stay 100% opaque, while tips & temple fade wisps feather smoothly
        m_strand_material->SetProperty(MaterialProperty::AlphaBlend, 0.0f);
        m_strand_material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
        m_strand_material->SetProperty(MaterialProperty::ThinWalled, 1.0f);
        m_strand_material->SetProperty(MaterialProperty::TerrainBlend, 0.0f);
        if (m_strand_texture)
        {
            m_strand_material->SetTexture(MaterialTextureType::Color, m_strand_texture);
        }
    }

    void StrandHair::CreateDynamicMesh()
    {
        const uint32_t strand_count       = static_cast<uint32_t>(m_strands.size());
        const uint32_t verts_per_strand   = k_nodes_per_strand * 2;
        const uint32_t indices_per_strand = (k_nodes_per_strand - 1) * 6;
        const uint32_t total_verts        = strand_count * verts_per_strand;
        const uint32_t total_indices      = strand_count * indices_per_strand;

        m_vertices.assign(total_verts, RHI_Vertex_PosTexNorTan{});
        vector<uint32_t> indices(total_indices);

        // Estimate the optical depth above each fiber once in the rest pose.
        // Store projected fiber area per cell face, using compact support so
        // uncovered tips and the silhouette can still catch the light.
        constexpr int side = 80;
        const float cell_size = 0.004f * m_face_scale;
        vector<float> density(side * side * side, 0.0f);
        const auto grid = [&](const Vector3& p)
        {
            return (p - m_head_center_local) / cell_size + Vector3(40.0f, 40.0f, 40.0f);
        };
        const auto index = [](const Vector3& p)
        {
            const int x = static_cast<int>(floorf(p.x));
            const int y = static_cast<int>(floorf(p.y));
            const int z = static_cast<int>(floorf(p.z));
            if (x < 0 || y < 0 || z < 0 || x >= side || y >= side || z >= side)
                return -1;
            return x + side * (y + side * z);
        };
        for (const ChildStrand& fiber : m_strands)
        {
            for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
            {
                const Vector3 a = grid(fiber.rest_head[k - 1]);
                const Vector3 b = grid(fiber.rest_head[k]);
                const float length = Vector3::Distance(a, b);
                const int samples = clamp(static_cast<int>(ceilf(length)), 1, 32);
                const float area = length * min(fiber.width_root / cell_size, 0.045f) / samples;
                for (int j = 0; j < samples; ++j)
                {
                    const int i = index(Vector3::Lerp(a, b, (j + 0.5f) / samples));
                    if (i >= 0)
                        density[i] += area;
                }
            }
        }
        const auto shade_index = [&](const ChildStrand& fiber)
        {
            float depth = 0.0f;
            for (uint32_t k = 1; k + 1 < k_nodes_per_strand; ++k)
            {
                const Vector3 p = grid(fiber.rest_head[k]);
                const Vector3 out = (fiber.rest_head[k] - m_head_center_local).Normalized();
                for (int j = 1; j <= 5; ++j)
                {
                    const int i = index(p + out * static_cast<float>(j));
                    if (i >= 0)
                        depth += density[i];
                }
            }
            const float transmission = expf(-0.25f * depth / (k_nodes_per_strand - 2));
            return static_cast<uint32_t>((1.0f - transmission) * 7.0f + 0.5f);
        };

        // Eight occlusion levels with four pigment columns per level.
        if (strand_count) ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
        {
        for (uint32_t s = first; s < last; ++s)
        {
            const uint32_t v_base = s * verts_per_strand;
            const uint32_t i_base = s * indices_per_strand;
            const float tile = static_cast<float>(shade_index(m_strands[s]) * 4 + m_strands[s].melanin_col);
            const float u0 = (tile + 0.08f) / 32.0f;
            const float u1 = (tile + 0.92f) / 32.0f;
            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
            {
                const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                m_vertices[v_base + k * 2 + 0].set_uv(u0, t);
                m_vertices[v_base + k * 2 + 1].set_uv(u1, t);
            }
            for (uint32_t seg = 0; seg < k_nodes_per_strand - 1; ++seg)
            {
                const uint32_t r0 = v_base + seg * 2;
                const uint32_t r1 = r0 + 2;
                const uint32_t o  = i_base + seg * 6;
                // Clockwise front-facing winding (FrontCounterClockwise = false) so g_buffer never flips strand normals inward!
                indices[o + 0] = r0 + 0;
                indices[o + 1] = r0 + 1;
                indices[o + 2] = r1 + 0;
                indices[o + 3] = r0 + 1;
                indices[o + 4] = r1 + 1;
                indices[o + 5] = r1 + 0;
            }
        }
        }, strand_count);

        m_strand_mesh = make_shared<Mesh>();
        m_strand_mesh->SetObjectName("strand_hair_groom");
        m_strand_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
        m_strand_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
        m_strand_mesh->SetDynamic(true);
        // Ribbon triangles are already sequential. Spatial clustering of the
        // unposed, coincident vertices degenerates to a quadratic search.
        m_strand_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessMeshletsScan), true);
        m_strand_mesh->AddGeometry(m_vertices, indices);
        m_strand_mesh->CreateGpuBuffers();

        CreateStrandMaterial();

        // Entity follows head_to_world directly so ribbon vertices live in head-local space:
        // - Zero per-vertex matrix transforms during ribbon expansion
        // - Hardware entity transform/prev_transform gives free TAA motion vectors for head breathing, turns & spins!
        m_strand_entity = World::CreateEntity();
        m_strand_entity->SetObjectName("strand_hair_groom");
        m_strand_entity->SetTransient(true);

        m_strand_render = m_strand_entity->AddComponent<Render>();
        m_strand_render->SetMesh(m_strand_mesh.get(), 0);
        m_strand_render->SetMaterial(m_strand_material);
        // Exclude sub-millimeter needle strands from 1-spp RT shadows (prevents noisy salt-and-pepper forehead shadow speckle & skips per-frame BLAS refits!)
        m_strand_render->SetFlag(RenderFlags::CastsShadows, false);
        m_strand_render->SetFlag(RenderFlags::ExcludeFromRayTracing, true);
        m_strand_render->SetFlag(RenderFlags::ExcludeFromTerrainBlend, true);

        m_global_vertex_offset = m_strand_render->GetVertexOffset();
    }

    void StrandHair::CreateBrowDynamicMesh()
    {
        if (m_brow_strands.empty())
        {
            return;
        }

        const uint32_t brow_count         = static_cast<uint32_t>(m_brow_strands.size());
        const uint32_t verts_per_strand   = k_nodes_per_brow * 2;
        const uint32_t indices_per_strand = (k_nodes_per_brow - 1) * 6;
        const uint32_t total_verts        = brow_count * verts_per_strand;
        const uint32_t total_indices      = brow_count * indices_per_strand;

        m_brow_vertices.assign(total_verts, RHI_Vertex_PosTexNorTan{});
        vector<uint32_t> indices(total_indices);

        for (uint32_t s = 0; s < brow_count; ++s)
        {
            const uint32_t v_base = s * verts_per_strand;
            const uint32_t i_base = s * indices_per_strand;
            const float u0 = static_cast<float>(m_brow_strands[s].melanin_col) * 0.25f + 0.02f;
            const float u1 = u0 + 0.21f;
            for (uint32_t k = 0; k < k_nodes_per_brow; ++k)
            {
                const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_brow - 1);
                m_brow_vertices[v_base + k * 2 + 0].set_uv(u0, t);
                m_brow_vertices[v_base + k * 2 + 1].set_uv(u1, t);
            }
            for (uint32_t seg = 0; seg < k_nodes_per_brow - 1; ++seg)
            {
                const uint32_t r0 = v_base + seg * 2;
                const uint32_t r1 = r0 + 2;
                const uint32_t o  = i_base + seg * 6;
                // Clockwise front-facing winding (FrontCounterClockwise = false) so g_buffer never flips brow normals inward!
                indices[o + 0] = r0 + 0;
                indices[o + 1] = r0 + 1;
                indices[o + 2] = r1 + 0;
                indices[o + 3] = r0 + 1;
                indices[o + 4] = r1 + 1;
                indices[o + 5] = r1 + 0;
            }
        }

        m_brow_mesh = make_shared<Mesh>();
        m_brow_mesh->SetObjectName("strand_eyebrows_groom");
        m_brow_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
        m_brow_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
        m_brow_mesh->SetDynamic(true);
        // Ribbon triangles are already sequential. Spatial clustering of the
        // unposed, coincident vertices degenerates to a quadratic search.
        m_brow_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessMeshletsScan), true);
        m_brow_mesh->AddGeometry(m_brow_vertices, indices);
        m_brow_mesh->CreateGpuBuffers();

        CreateStrandMaterial();

        static mutex brow_texture_mutex;
        static weak_ptr<RHI_Texture> shared_brow_tex;
        {
            lock_guard<mutex> lock(brow_texture_mutex);
            m_brow_texture = shared_brow_tex.lock();
            if (!m_brow_texture)
            {
                constexpr uint32_t tex_size = 256;
                vector<uint8_t> pixels;
                generate_brow_texture_rgba(pixels, tex_size, tex_size);
                vector<RHI_Texture_Slice> slices(1);
                slices[0].mips.resize(1);
                slices[0].mips[0].bytes.resize(pixels.size());
                memcpy(slices[0].mips[0].bytes.data(), pixels.data(), pixels.size());
                m_brow_texture = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    tex_size,
                    tex_size,
                    1,
                    1,
                    RHI_Format::R8G8B8A8_Unorm,
                    RHI_Texture_Srv | RHI_Texture_Srgb,
                    "strand_eyebrows_fiber_feathered",
                    std::move(slices)
                );
                shared_brow_tex = m_brow_texture;
            }
        }

        // Dedicated feathered matte eyebrow material harmonizing with active hair color
        m_brow_material = make_shared<Material>();
        m_brow_material->SetPersistent(false);
        m_brow_material->SetResourceName("strand_eyebrows_groom" + string(EXTENSION_MATERIAL));
        m_brow_material->SetColor(compute_brow_color(m_hair_color));
        m_brow_material->SetProperty(MaterialProperty::Roughness, 0.62f);
        m_brow_material->SetProperty(MaterialProperty::Metalness, 0.0f);
        m_brow_material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
        m_brow_material->SetProperty(MaterialProperty::Anisotropic, 1.0f);
        m_brow_material->SetProperty(MaterialProperty::IsHair, 1.0f);
        m_brow_material->SetProperty(MaterialProperty::AlphaCutoff, 0.04f);
        m_brow_material->SetProperty(MaterialProperty::AlphaBlend, 0.0f);
        m_brow_material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
        m_brow_material->SetProperty(MaterialProperty::ThinWalled, 1.0f);
        m_brow_material->SetProperty(MaterialProperty::TerrainBlend, 0.0f);
        if (m_brow_texture)
        {
            m_brow_material->SetTexture(MaterialTextureType::Color, m_brow_texture);
        }

        m_brow_entity = World::CreateEntity();
        m_brow_entity->SetObjectName("strand_eyebrows_groom");
        m_brow_entity->SetTransient(true);

        m_brow_render = m_brow_entity->AddComponent<Render>();
        m_brow_render->SetMesh(m_brow_mesh.get(), 0);
        m_brow_render->SetMaterial(m_brow_material);
        // Disable hard RT shadows on tiny 0.1mm skin-hugging brow hairs so warm SSS skin shows naturally between individual hairs!
        m_brow_render->SetFlag(RenderFlags::CastsShadows, false);
        m_brow_render->SetFlag(RenderFlags::ExcludeFromRayTracing, true);
        m_brow_render->SetFlag(RenderFlags::ExcludeFromTerrainBlend, true);

        m_brow_vertex_offset = m_brow_render->GetVertexOffset();
    }

    void StrandHair::BuildEyebrowStrands(
        Mesh* source_mesh,
        const vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
        const vector<Render*>& eyebrow_renders,
        const vector<Render*>& head_skin_renders,
        const Matrix& inv_head_bind,
        const Vector3& eye_mid_bind,
        const Vector3& eye_right_bind,
        const Vector3& eye_up_bind,
        const Vector3& eye_forward_bind,
        float face_scale
    )
    {
        m_brow_strands.clear();
        m_source_brow_entities.clear();

        if (!source_mesh || eyebrow_renders.empty())
        {
            return;
        }

        const vector<uint32_t>& mesh_indices = source_mesh->GetIndices();
        const FastAffine inv_aff = FastAffine::FromMatrix(inv_head_bind);
        const float inv_s = 1.0f / max(face_scale, 0.25f);

        // Collect actual forehead/brow-ridge skin triangles from head_skin_renders so every single 3D eyebrow hair
        // snaps onto the exact interpolated skin triangle surface (never buried underneath curved brow triangles!).
        struct SkinTri
        {
            Vector3 pa, pb, pc;
            Vector3 na, nb, nc;
        };
        vector<SkinTri> brow_skin_tris;
        brow_skin_tris.reserve(512);
        for (Render* render : head_skin_renders)
        {
            if (!render)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= source_mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& range = source_mesh->GetSubMesh(sub_idx).root;
            if (range.vertex_count == 0 || range.index_count < 3 ||
                range.vertex_offset + range.vertex_count > bind_vertices.size() ||
                range.index_offset + range.index_count > mesh_indices.size())
            {
                continue;
            }
            auto in_brow_box = [&](const Vector3& p) -> bool
            {
                const Vector3 rel = p - eye_mid_bind;
                const float fx = Vector3::Dot(rel, eye_right_bind) * inv_s;
                const float fy = Vector3::Dot(rel, eye_up_bind) * inv_s;
                const float fz = Vector3::Dot(rel, eye_forward_bind) * inv_s;
                return fabsf(fx) < 0.115f && fy > -0.005f && fy < 0.068f && fz > -0.030f;
            };
            auto sanitize_n = [&](Vector3 n) -> Vector3
            {
                if (Vector3::Dot(n, eye_forward_bind) < 0.0f)
                {
                    n = -n;
                }
                return n.LengthSquared() > 1e-8f ? n.Normalized() : eye_forward_bind;
            };
            for (uint32_t i = 0; i + 2 < range.index_count; i += 3)
            {
                const uint32_t ia = mesh_indices[range.index_offset + i + 0];
                const uint32_t ib = mesh_indices[range.index_offset + i + 1];
                const uint32_t ic = mesh_indices[range.index_offset + i + 2];
                if (ia >= range.vertex_count || ib >= range.vertex_count || ic >= range.vertex_count)
                {
                    continue;
                }
                const RHI_Vertex_PosTexNorTan& va = bind_vertices[range.vertex_offset + ia];
                const RHI_Vertex_PosTexNorTan& vb = bind_vertices[range.vertex_offset + ib];
                const RHI_Vertex_PosTexNorTan& vc = bind_vertices[range.vertex_offset + ic];
                const Vector3 pa = va.get_position();
                const Vector3 pb = vb.get_position();
                const Vector3 pc = vc.get_position();
                if (in_brow_box(pa) || in_brow_box(pb) || in_brow_box(pc))
                {
                    brow_skin_tris.push_back({ pa, pb, pc, sanitize_n(va.get_normal()), sanitize_n(vb.get_normal()), sanitize_n(vc.get_normal()) });
                }
            }
        }

        auto snap_to_brow_skin = [&](const Vector3& p_bind, float offset_above_skin, Vector3& out_skin_n) -> Vector3
        {
            if (brow_skin_tris.empty())
            {
                return p_bind;
            }
            float best_d2    = 1e9f;
            Vector3 best_pos = p_bind;
            Vector3 best_n   = out_skin_n;
            for (const SkinTri& st : brow_skin_tris)
            {
                float wa, wb, wc;
                const Vector3 q = closest_point_on_triangle(p_bind, st.pa, st.pb, st.pc, wa, wb, wc);
                const float d2  = Vector3::DistanceSquared(p_bind, q);
                if (d2 < best_d2)
                {
                    best_d2  = d2;
                    best_pos = q;
                    best_n   = st.na * wa + st.nb * wb + st.nc * wc;
                }
            }
            out_skin_n = best_n.LengthSquared() > 1e-8f ? best_n.Normalized() : eye_forward_bind;
            return best_pos + out_skin_n * offset_above_skin;
        };

        struct BrowTri
        {
            Vector3 pa, pb, pc;
            Vector3 na, nb, nc;
            float   cdf_area = 0.0f;
            int     side     = 0; // 0 = left (fx < 0), 1 = right (fx >= 0)
        };

        vector<BrowTri> tris[2];
        float fx_min[2] = {  1e9f,  1e9f };
        float fx_max[2] = { -1e9f, -1e9f };

        // 16 horizontal profile bins per brow to capture exact top/bottom arch contour
        constexpr int k_bins = 16;
        float bin_ymin[2][k_bins];
        float bin_ymax[2][k_bins];
        for (int s = 0; s < 2; ++s)
        {
            for (int b = 0; b < k_bins; ++b)
            {
                bin_ymin[s][b] =  1e9f;
                bin_ymax[s][b] = -1e9f;
            }
        }

        for (Render* render : eyebrow_renders)
        {
            if (!render)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= source_mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& range = source_mesh->GetSubMesh(sub_idx).root;
            if (range.vertex_count < 3 || range.index_count < 3 ||
                range.vertex_offset + range.vertex_count > bind_vertices.size() ||
                range.index_offset + range.index_count > mesh_indices.size())
            {
                continue;
            }

            if (Entity* brow_ent = render->GetEntity())
            {
                m_source_brow_entities.push_back(brow_ent);
            }

            const uint32_t v_off = range.vertex_offset;
            const uint32_t v_cnt = range.vertex_count;
            const uint32_t i_off = range.index_offset;
            const uint32_t i_cnt = range.index_count;

            for (uint32_t i = 0; i + 2 < i_cnt; i += 3)
            {
                const uint32_t ia = mesh_indices[i_off + i + 0];
                const uint32_t ib = mesh_indices[i_off + i + 1];
                const uint32_t ic = mesh_indices[i_off + i + 2];
                if (ia >= v_cnt || ib >= v_cnt || ic >= v_cnt)
                {
                    continue;
                }
                const Vector3 pa = bind_vertices[v_off + ia].get_position();
                const Vector3 pb = bind_vertices[v_off + ib].get_position();
                const Vector3 pc = bind_vertices[v_off + ic].get_position();
                const Vector3 center = (pa + pb + pc) * (1.0f / 3.0f);
                const float area = Vector3::Cross(pb - pa, pc - pa).Length() * 0.5f;
                if (area < 1e-10f)
                {
                    continue;
                }

                const float fx = Vector3::Dot(center - eye_mid_bind, eye_right_bind) * inv_s;
                const int side = fx < 0.0f ? 0 : 1;
                const float ax = fabsf(fx);
                fx_min[side] = min(fx_min[side], ax);
                fx_max[side] = max(fx_max[side], ax);

                BrowTri bt;
                bt.pa = pa; bt.pb = pb; bt.pc = pc;
                bt.na = bind_vertices[v_off + ia].get_normal();
                bt.nb = bind_vertices[v_off + ib].get_normal();
                bt.nc = bind_vertices[v_off + ic].get_normal();
                bt.cdf_area = area;
                bt.side = side;
                tris[side].push_back(bt);
            }
        }

        if (tris[0].empty() && tris[1].empty())
        {
            return;
        }

        // Build vertical contour profile & area CDF for both brows
        for (int side = 0; side < 2; ++side)
        {
            const float span = max(fx_max[side] - fx_min[side], 0.005f);
            float accum = 0.0f;
            for (BrowTri& bt : tris[side])
            {
                accum += bt.cdf_area;
                bt.cdf_area = accum;

                const Vector3 pts[7] =
                {
                    bt.pa, bt.pb, bt.pc,
                    (bt.pa + bt.pb) * 0.5f,
                    (bt.pb + bt.pc) * 0.5f,
                    (bt.pc + bt.pa) * 0.5f,
                    (bt.pa + bt.pb + bt.pc) * (1.0f / 3.0f)
                };
                for (int k = 0; k < 7; ++k)
                {
                    const Vector3 rel = pts[k] - eye_mid_bind;
                    const float ax = fabsf(Vector3::Dot(rel, eye_right_bind) * inv_s);
                    const float fy = Vector3::Dot(rel, eye_up_bind) * inv_s;
                    const float u  = clamp((ax - fx_min[side]) / span, 0.0f, 0.999f);
                    const int bin  = static_cast<int>(u * static_cast<float>(k_bins));
                    bin_ymin[side][bin] = min(bin_ymin[side][bin], fy);
                    bin_ymax[side][bin] = max(bin_ymax[side][bin], fy);
                }
            }

            // Fill any sparse/empty bin by interpolating from nearest valid neighbors so there is never a vertical gap
            for (int b = 0; b < k_bins; ++b)
            {
                if (bin_ymin[side][b] <= bin_ymax[side][b])
                {
                    continue;
                }
                int bl = b - 1;
                while (bl >= 0 && bin_ymin[side][bl] > bin_ymax[side][bl])
                {
                    --bl;
                }
                int br = b + 1;
                while (br < k_bins && bin_ymin[side][br] > bin_ymax[side][br])
                {
                    ++br;
                }
                if (bl >= 0 && br < k_bins)
                {
                    const float t = static_cast<float>(b - bl) / static_cast<float>(br - bl);
                    bin_ymin[side][b] = bin_ymin[side][bl] + (bin_ymin[side][br] - bin_ymin[side][bl]) * t;
                    bin_ymax[side][b] = bin_ymax[side][bl] + (bin_ymax[side][br] - bin_ymax[side][bl]) * t;
                }
                else if (bl >= 0)
                {
                    bin_ymin[side][b] = bin_ymin[side][bl];
                    bin_ymax[side][b] = bin_ymax[side][bl];
                }
                else if (br < k_bins)
                {
                    bin_ymin[side][b] = bin_ymin[side][br];
                    bin_ymax[side][b] = bin_ymax[side][br];
                }
            }
        }

        auto gauss2 = [](float dx, float sx, float dy, float sy) -> float
        {
            const float u  = dx / sx;
            const float v  = dy / sy;
            const float r2 = u * u + v * v;
            return r2 < 9.0f ? expf(-0.5f * r2) : 0.0f;
        };

        // Generate fine brow fibers with airy thin feathered perimeters
        constexpr uint32_t k_hairs_per_brow = 970;
        m_brow_strands.reserve(k_hairs_per_brow * 2);

        for (int side = 0; side < 2; ++side)
        {
            if (tris[side].empty())
            {
                continue;
            }
            const float total_area = tris[side].back().cdf_area;
            const float span       = max(fx_max[side] - fx_min[side], 0.005f);
            const float out_sign   = (side == 0) ? -1.0f : 1.0f;
            const Vector3 out_axis = eye_right_bind * out_sign;

            uint32_t placed   = 0;
            uint32_t attempts = 0;
            while (placed < k_hairs_per_brow && attempts < k_hairs_per_brow * 18)
            {
                const uint32_t seed = static_cast<uint32_t>(side) * 918723u + attempts * 1664525u + 1013904223u;
                ++attempts;

                const float r_tri = hash01(seed + 1u) * total_area;
                auto it = lower_bound(tris[side].begin(), tris[side].end(), r_tri, [](const BrowTri& a, float val)
                {
                    return a.cdf_area < val;
                });
                const BrowTri& bt = (it != tris[side].end()) ? *it : tris[side].back();

                float su = hash01(seed + 2u);
                float sv = hash01(seed + 3u);
                if (su + sv > 1.0f)
                {
                    su = 1.0f - su;
                    sv = 1.0f - sv;
                }
                const float sw = 1.0f - su - sv;

                const Vector3 raw_root_bind = bt.pa * sw + bt.pb * su + bt.pc * sv;
                Vector3 n_bind = bt.na * sw + bt.nb * su + bt.nc * sv;
                if (Vector3::Dot(n_bind, eye_forward_bind) < 0.0f)
                {
                    n_bind = -n_bind;
                }
                n_bind = n_bind.LengthSquared() > 1e-8f ? n_bind.Normalized() : eye_forward_bind;
                // Snap root cleanly onto forehead skin triangle surface (+0.07mm proud so roots never Z-fight or self-occlude dark!)
                const Vector3 root_bind = snap_to_brow_skin(raw_root_bind, 0.00007f * face_scale, n_bind);

                const Vector3 rel = root_bind - eye_mid_bind;
                const float fx = Vector3::Dot(rel, eye_right_bind) * inv_s;
                const float fy = Vector3::Dot(rel, eye_up_bind) * inv_s;
                const float fz = Vector3::Dot(rel, eye_forward_bind) * inv_s;
                const float ax = fabsf(fx);
                const float u_brow = clamp((ax - fx_min[side]) / span, 0.0f, 1.0f);
                if (u_brow > 0.94f)
                {
                    continue;
                }
                const int   bin    = clamp(static_cast<int>(u_brow * static_cast<float>(k_bins)), 0, k_bins - 1);

                const float ymin = bin_ymin[side][bin];
                const float ymax = bin_ymax[side][bin];
                const float h    = max(ymax - ymin, 0.002f);
                const float v_brow = clamp(((fy - ymin) / h) * 2.0f - 1.0f, -1.0f, 1.0f); // -1 bottom, +1 top

                // Natural anatomical brow density: gentle central spine that feathers softly into airy thin translucent hairs
                // across the upper/lower perimeter, sparse upward-sweeping inner head, and delicate outer tail
                const float rim_limit  = 1.00f - 0.28f * smoothstep_f(0.56f, 0.94f, u_brow);
                const float edge_fall  = 1.0f - smoothstep_f(rim_limit * 0.14f, rim_limit, fabsf(v_brow));
                const float edge_prob  = 0.08f + 0.92f * (edge_fall * edge_fall);
                const float inner_prob = 0.16f + 0.84f * smoothstep_f(0.0f, 0.30f, u_brow);
                const float tail_prob  = 1.0f - 0.64f * smoothstep_f(0.56f, 0.94f, u_brow);
                if (hash01(seed + 4u) > edge_prob * inner_prob * tail_prob)
                {
                    continue;
                }

                // Measure how far this hair sits toward the brow perimeter, inner head, or outer tail
                const float v_perim     = smoothstep_f(0.18f, rim_limit * 0.94f, fabsf(v_brow));
                const float inner_perim = smoothstep_f(0.30f, 0.0f, u_brow);
                const float tail_perim  = smoothstep_f(0.58f, 0.94f, u_brow);
                const float perimeter_t = max(v_perim, max(inner_perim * 0.92f, tail_perim * 0.86f));
                const bool  is_perim    = perimeter_t > 0.36f;

                // Two-layer anatomical groom: fine translucent under-hairs & wispy perimeter hairs + sculpted directional guard hairs
                const bool  is_guard = !is_perim && (hash01(seed + 10u) > 0.62f);
                const float r_ang    = (hash01(seed + 5u) - 0.5f) * (is_guard ? 0.16f : 0.26f);
                const float r_len    = hash01(seed + 6u);
                const float r_w      = hash01(seed + 7u);
                const float r_loft   = hash01(seed + 8u);

                // Inner head sweeps naturally upward (~65-75 deg); upper & lower rims converge into the central herringbone ridge
                const float inner_up = smoothstep_f(0.42f, 0.0f, u_brow) * (1.0f - smoothstep_f(0.25f, 0.82f, v_brow));
                const float tail_dn  = smoothstep_f(0.54f, 0.94f, u_brow);
                const float rim_conv = (v_brow > 0.0f) ? (-v_brow * 0.60f) : (-v_brow * 0.52f);
                float up_bias  = inner_up * 1.42f + rim_conv * (1.0f - tail_dn * 0.42f) - tail_dn * 0.44f + r_ang;
                float out_bias = 0.26f + 0.74f * (1.0f - inner_up * 0.68f);

                Vector3 grow_bind = out_axis * out_bias + eye_up_bind * up_bias;
                grow_bind -= n_bind * Vector3::Dot(grow_bind, n_bind);
                grow_bind = grow_bind.LengthSquared() > 1e-8f ? grow_bind.Normalized() : out_axis;

                const float body_len  = (0.62f + 0.38f * smoothstep_f(0.0f, 0.24f, u_brow) * (1.0f - 0.45f * smoothstep_f(0.58f, 0.94f, u_brow)));
                const float perim_len = 1.0f - 0.28f * perimeter_t;
                const float hair_len  = (is_guard ? (0.0046f + 0.0022f * r_len) : (0.0027f + 0.0018f * r_len)) * body_len * perim_len * face_scale;
                const float base_off  = (is_guard ? 0.00018f : 0.00012f) * face_scale;
                const float arch_h    = (is_guard ? (0.00009f + 0.00009f * r_loft) : (0.00004f + 0.00005f * r_loft)) * face_scale;

                BrowStrand bs;
                const float w_scale = 1.0f - 0.46f * perimeter_t;
                bs.width_root   = (is_guard ? (0.000052f + 0.000022f * r_w) : (0.000042f + 0.000020f * r_w)) * w_scale * face_scale;
                bs.is_perimeter = is_perim ? 1u : 0u;
                // Map translucency column strictly so ONLY the thin central core uses col 0, mid uses col 1-2, and outer ~45% uses airy col 2-3
                const float col_jitter = hash01(seed + 9u);
                if (perimeter_t > 0.56f)
                {
                    bs.melanin_col = 3u;
                }
                else if (perimeter_t > 0.28f)
                {
                    bs.melanin_col = (col_jitter > 0.38f) ? 3u : 2u;
                }
                else if (perimeter_t > 0.10f)
                {
                    bs.melanin_col = (col_jitter > 0.48f) ? 2u : 1u;
                }
                else
                {
                    bs.melanin_col = (col_jitter > 0.58f) ? 1u : 0u;
                }
                bs.normal_head = inv_aff.Dir(n_bind);
                bs.normal_head = bs.normal_head.LengthSquared() > 1e-8f ? bs.normal_head.Normalized() : m_head_fwd_local;

                // Exact same facial expression Gaussian weights as animator.cpp so brows deform 100% in lockstep with forehead skin!
                const float front_mask     = smoothstep_f(-0.025f, 0.012f, fz);
                const float below_hairline = smoothstep_f(0.056f, 0.032f, fy);
                const float brow_env       = front_mask * below_hairline;
                bs.side_sign = clamp(fx / 0.012f, -1.0f, 1.0f);
                bs.w_inner_l = brow_env * gauss2(fx + 0.016f, 0.014f, fy - 0.021f, 0.013f);
                bs.w_inner_r = brow_env * gauss2(fx - 0.016f, 0.014f, fy - 0.021f, 0.013f);
                bs.w_outer_l = brow_env * gauss2(fx + 0.045f, 0.017f, fy - 0.020f, 0.013f);
                bs.w_outer_r = brow_env * gauss2(fx - 0.045f, 0.017f, fy - 0.020f, 0.013f);

                for (uint32_t k = 0; k < k_nodes_per_brow; ++k)
                {
                    const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_brow - 1);
                    const float skin_offset = (k == 0)
                        ? (0.00007f * face_scale)
                        : (base_off + arch_h * sinf(t * 2.55f));
                    const Vector3 raw_p = root_bind + grow_bind * (hair_len * t) - eye_up_bind * (0.00018f * t * t * face_scale);
                    Vector3 node_n = n_bind;
                    const Vector3 p_bind = (k == 0) ? root_bind : snap_to_brow_skin(raw_p, skin_offset, node_n);
                    bs.rest_head[k] = inv_aff.Point(p_bind);
                }

                m_brow_strands.push_back(bs);
                ++placed;
            }
        }

        if (!m_brow_strands.empty())
        {
            CreateBrowDynamicMesh();
            m_brow_dirty = true;
            SP_LOG_INFO("StrandHair built %u individual 3D eyebrow hairs (%u vertices)",
                static_cast<uint32_t>(m_brow_strands.size()),
                static_cast<uint32_t>(m_brow_vertices.size()));
        }
    }

    void StrandHair::AttachFacialHair(const vector<RHI_Vertex_PosTexNorTan>& vertices, const Matrix& head)
    {
        if (m_face_anchors.empty())
            return;

        const FastAffine inverse = FastAffine::FromMatrix(head.Inverted());
        for (auto& a : m_face_anchors)
        {
            Vector3 pos = Vector3::Zero;
            Vector3 skin_normal = Vector3::Zero;
            for (uint32_t j = 0; j < 3; ++j)
            {
                if (a.vertex[j] >= vertices.size())
                    return;
                pos += vertices[a.vertex[j]].get_position() * a.weight[j];
                skin_normal += vertices[a.vertex[j]].get_normal() * a.weight[j];
            }
            a.displacement = inverse.Point(pos) - a.rest;
            if (skin_normal.LengthSquared() > 1e-8f)
                a.normal = inverse.Dir(skin_normal).Normalized();
        }
        m_brow_dirty = true;
    }

    void StrandHair::UpdateEyebrowRibbons(const Vector3& cam_head, const BrowExpressionPose& brow_pose)
    {
        if (m_brow_strands.empty() || !m_brow_render)
        {
            return;
        }

        const float pose_delta =
            fabsf(brow_pose.inner_l - m_last_brow_pose.inner_l) +
            fabsf(brow_pose.inner_r - m_last_brow_pose.inner_r) +
            fabsf(brow_pose.outer_l - m_last_brow_pose.outer_l) +
            fabsf(brow_pose.outer_r - m_last_brow_pose.outer_r) +
            fabsf(brow_pose.knit    - m_last_brow_pose.knit);
        const bool cam_moved = Vector3::DistanceSquared(cam_head, m_last_brow_cam_head) > 0.0006f;

        if (!m_brow_dirty && pose_delta < 1e-4f && !cam_moved)
        {
            return;
        }

        m_last_brow_pose     = brow_pose;
        m_last_brow_cam_head = cam_head;
        m_brow_dirty         = false;

        constexpr float k_brow_width[k_nodes_per_brow]   = { 0.48f, 1.00f, 0.47f, 0.0f };
        constexpr float k_brow_aa_fade[k_nodes_per_brow] = { 0.48f, 1.00f, 0.47f, 0.0f };
        constexpr float k_inv_edge_n = 0.962964f;

        const uint32_t brow_count = static_cast<uint32_t>(m_brow_strands.size());
        const float s = m_face_scale;

        ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; ++i)
            {
                const BrowStrand& bs = m_brow_strands[i];

                // Exact same brow expression displacement as Animator::StepProceduralEyes (lockstep with forehead skin)
                const float brow_y =
                    bs.w_inner_l * brow_pose.inner_l * 0.0068f +
                    bs.w_inner_r * brow_pose.inner_r * 0.0068f +
                    bs.w_outer_l * brow_pose.outer_l * 0.0072f +
                    bs.w_outer_r * brow_pose.outer_r * 0.0072f;
                const float brow_in = bs.w_inner_l + bs.w_inner_r;
                const float dx = -bs.side_sign * brow_in * brow_pose.knit * 0.0042f;
                const float dy = brow_y;
                const float dz = brow_in * brow_pose.knit * 0.0018f - max(0.0f, brow_y) * 0.14f;
                const Vector3 expr_disp = !m_face_anchors.empty() ? m_face_anchors[i].displacement : (m_head_right_local * dx + m_head_up_local * dy + m_head_fwd_local * dz) * s;

                Vector3 pts[k_nodes_per_brow];
                for (uint32_t k = 0; k < k_nodes_per_brow; ++k)
                {
                    pts[k] = bs.rest_head[k] + expr_disp;
                }

                Vector3 shaft_normal = bs.normal_head;
                if (!m_face_anchors.empty())
                {
                    // Rotate about the attached root. Translation alone can bury
                    // a nearly tangent brow hair when the ridge tilts.
                    const Vector3 normal = m_face_anchors[i].normal;
                    shaft_normal = normal;
                    const Vector3 axis = Vector3::Cross(bs.normal_head, normal);
                    const float denom = 1.0f + Vector3::Dot(bs.normal_head, normal);
                    if (denom > 1e-4f && axis.LengthSquared() > 1e-10f)
                    {
                        for (uint32_t k = 1; k < k_nodes_per_brow; ++k)
                        {
                            const Vector3 first = Vector3::Cross(axis, pts[k] - pts[0]);
                            pts[k] += first + Vector3::Cross(axis, first) / denom;
                        }
                    }
                }

                const Vector3 to_cam = cam_head - pts[1];
                const float cam_dist = max(to_cam.Length(), 0.05f);
                const Vector3 view_dir = to_cam * (1.0f / cam_dist);
                const float aa_floor_base = cam_dist * (bs.is_perimeter ? 0.000029f : 0.000041f); // true fine 0.06mm individual brow hairs with translucent perimeter

                const uint32_t v_base = i * (k_nodes_per_brow * 2);

                for (uint32_t k = 0; k < k_nodes_per_brow; ++k)
                {
                    Vector3 tangent;
                    if (k == 0) tangent = pts[1] - pts[0];
                    else if (k + 1 == k_nodes_per_brow) tangent = pts[k] - pts[k - 1];
                    else tangent = pts[k + 1] - pts[k - 1];
                    const float tl2 = tangent.LengthSquared();
                    tangent = tl2 > 1e-10f ? (tangent * (1.0f / sqrtf(tl2))) : m_head_right_local;

                    Vector3 right = Vector3::Cross(tangent, view_dir);
                    float rl2 = right.LengthSquared();
                    if (rl2 < 1e-6f)
                    {
                        right = Vector3::Cross(tangent, m_head_up_local);
                        rl2 = right.LengthSquared();
                        if (rl2 < 1e-6f) { right = m_head_right_local; rl2 = 1.0f; }
                    }
                    right *= (1.0f / sqrtf(rl2));

                    float half_w = 0.0f;
                    if (k + 1 < k_nodes_per_brow)
                    {
                        const float geom_hw = bs.width_root * k_brow_width[k] * 0.5f;
                        const float floor_w = aa_floor_base * k_brow_aa_fade[k];
                        half_w = sqrtf(geom_hw * geom_hw + floor_w * floor_w);
                    }

                    Vector3 base_n = shaft_normal - tangent * Vector3::Dot(shaft_normal, tangent);
                    const float bnl2 = base_n.LengthSquared();
                    base_n = bnl2 > 1e-8f ? (base_n * (1.0f / sqrtf(bnl2))) : m_head_fwd_local;

                    const Vector3 n_left  = (base_n - right * 0.28f) * k_inv_edge_n;
                    const Vector3 n_right = (base_n + right * 0.28f) * k_inv_edge_n;

                    RHI_Vertex_PosTexNorTan& vl = m_brow_vertices[v_base + k * 2 + 0];
                    vl.set_position(pts[k] - right * half_w);
                    vl.set_normal(n_left);
                    vl.set_tangent(tangent);

                    RHI_Vertex_PosTexNorTan& vr = m_brow_vertices[v_base + k * 2 + 1];
                    vr.set_position(pts[k] + right * half_w);
                    vr.set_normal(n_right);
                    vr.set_tangent(tangent);
                }
            }
        }, brow_count);

        GeometryBuffer::UpdateVertices(m_brow_vertices.data(), m_brow_vertex_offset, static_cast<uint32_t>(m_brow_vertices.size()), true);
    }

    bool StrandHair::BuildFromHairRenders(
        Entity* owner_entity,
        Mesh* source_mesh,
        const vector<RHI_Vertex_PosTexNorTan>& bind_vertices,
        const vector<Render*>& hair_renders,
        const vector<Render*>& head_skin_renders,
        const vector<Render*>& eyebrow_renders,
        const vector<Render*>& beard_renders,
        const vector<Render*>& upper_lashes,
        const vector<Render*>& lower_lashes,
        int32_t head_joint,
        const Matrix& head_bind_global,
        const Vector3& head_center_bind,
        const Vector3& eye_mid_bind,
        const Vector3& eye_up_bind,
        const Vector3& eye_forward_bind,
        float face_scale
    )
    {
        Destroy();

        if (!owner_entity || !source_mesh || bind_vertices.empty() || hair_renders.empty() || head_joint < 0)
        {
            return false;
        }

        const vector<uint32_t>& mesh_indices = source_mesh->GetIndices();
        if (mesh_indices.empty())
        {
            return false;
        }

        m_head_joint = head_joint;
        m_face_scale = face_scale;
        const Matrix inv_head_bind = head_bind_global.Inverted();
        const FastAffine inv_aff   = FastAffine::FromMatrix(inv_head_bind);
        const Vector3 skull_center_bind = head_center_bind + eye_up_bind * (0.042f * face_scale) - eye_forward_bind * (0.012f * face_scale);
        m_head_center_local = inv_aff.Point(skull_center_bind);

        // Exact orthonormal anatomical (right, up, forward) basis in head-joint local space
        Vector3 up_local  = inv_aff.Dir(eye_up_bind);
        Vector3 fwd_local = inv_aff.Dir(eye_forward_bind);
        m_head_up_local    = up_local.LengthSquared() > 1e-8f ? up_local.Normalized() : Vector3::Up;
        fwd_local         -= m_head_up_local * Vector3::Dot(fwd_local, m_head_up_local);
        m_head_fwd_local   = fwd_local.LengthSquared() > 1e-8f ? fwd_local.Normalized() : Vector3::Forward;
        m_head_right_local = Vector3::Cross(m_head_up_local, m_head_fwd_local);
        m_head_right_local = m_head_right_local.LengthSquared() > 1e-8f ? m_head_right_local.Normalized() : Vector3::Right;

        // True world-vertical axis in bind pose so upright standing has EXACTLY 0 phantom forward/downward gravity!
        Vector3 rest_up = inv_aff.Dir(Vector3::Up);
        m_rest_up_local = rest_up.LengthSquared() > 1e-8f ? rest_up.Normalized() : m_head_up_local;

        // 0. Build trig-free 64x64 octahedral head/forehead skin surface collider
        BuildHeadSkinHeightmap(source_mesh, bind_vertices, head_skin_renders, inv_head_bind, eye_mid_bind, eye_up_bind, face_scale);
        m_neck_colliders.clear();
        m_neck_colliders.push_back({
            inv_aff.Point(head_center_bind - eye_up_bind * (0.072f * face_scale) - eye_forward_bind * (0.022f * face_scale)),
            0.056f * face_scale
        });

        // Collect the protruding helix on each side. Work in head space so the
        // clearance follows the joint and is independent of camera direction.
        vector<Vector3> ears[2];
        for (Render* render : head_skin_renders)
        {
            if (!render)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= source_mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& range = source_mesh->GetSubMesh(sub_idx).root;
            if (range.vertex_count == 0 || range.vertex_offset + range.vertex_count > bind_vertices.size())
            {
                continue;
            }
            for (uint32_t v = 0; v < range.vertex_count; ++v)
            {
                const Vector3 p_head = inv_aff.Point(bind_vertices[range.vertex_offset + v].get_position());
                const Vector3 rel    = p_head - m_head_center_local;
                const float   ax     = Vector3::Dot(rel, m_head_right_local);
                const float   ay     = Vector3::Dot(rel, m_head_up_local);
                const float   az     = Vector3::Dot(rel, m_head_fwd_local);
                if (fabsf(ax) > 0.079f * face_scale && ay > -0.095f * face_scale && ay < 0.068f * face_scale && az > -0.065f * face_scale && az < 0.055f * face_scale)
                {
                    ears[ax >= 0.0f].push_back(p_head);
                }
            }
        }

        const GroomData groom = read_groom(source_mesh->GetResourceFilePath());
        const bool authored = !groom.scalp.empty();
        const Vector3 eye_origin = inv_aff.Point(eye_mid_bind);
        auto prepare_strand = [&](ChildStrand& strand)
        {
            auto& pts = strand.rest_head;
            // A card may begin or end on the forehead. Feather both orientations
            // so disconnected bundles never read as dark dots on the hairline.
            for (uint32_t k : { 0u, k_nodes_per_strand - 1u })
            {
                const Vector3 rel = (pts[k] - eye_origin) / face_scale;
                const float ahead = Vector3::Dot(rel, m_head_fwd_local);
                const float height = Vector3::Dot(rel, m_head_up_local);
                if (!authored && ahead > -0.020f && height > 0.014f && height < 0.069f)
                {
                    strand.melanin_col = 3u;
                    strand.width_root = min(strand.width_root, 0.000095f * face_scale);
                    strand.is_fade = 1u;
                    break;
                }
            }
            const float clearance = 0.0035f * face_scale;
            const float x = Vector3::Dot(pts[0] - m_head_center_local, m_head_right_local);
            const auto& rim = ears[x >= 0.0f];
            float nearest = 0.032f * face_scale;
            for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
            {
                const Vector3 a = pts[k - 1];
                const Vector3 d = pts[k] - a;
                // Both segment endpoints lie medial to the nearest possible ear sample.
                const float lateral = max(fabsf(Vector3::Dot(a - m_head_center_local, m_head_right_local)),
                    fabsf(Vector3::Dot(pts[k] - m_head_center_local, m_head_right_local)));
                if (lateral + nearest < 0.079f * face_scale)
                    continue;
                const float len2 = max(d.LengthSquared(), 1e-12f);
                float cut = 1.0f;
                for (const Vector3& e : rim)
                {
                    const float u = Vector3::Dot(e - a, d) / len2;
                    const float dist2 = Vector3::DistanceSquared(a + d * clamp(u, 0.0f, 1.0f), e);
                    if (dist2 < nearest * nearest)
                        nearest = sqrtf(dist2);
                    if (dist2 < clearance * clearance)
                    {
                        const float radial2 = Vector3::DistanceSquared(a + d * u, e);
                        cut = min(cut, max(0.0f, u - sqrtf(max(0.0f, clearance * clearance - radial2) / len2)));
                    }
                }
                // Resample the curve up to first contact to preserve the taper.
                if (cut < 1.0f)
                {
                    const float end = k - 1 + cut;
                    if (end < 0.85f)
                        return false;
                    for (uint32_t n = k_nodes_per_strand - 1; n > 0; --n)
                    {
                        const float u = end * n / (k_nodes_per_strand - 1);
                        const uint32_t idx = min(static_cast<uint32_t>(u), k_nodes_per_strand - 2);
                        pts[n] = Vector3::Lerp(pts[idx], pts[idx + 1], u - idx);
                    }
                    strand.width_root *= 0.75f;
                    break;
                }
            }
            // A displacement bound on both endpoints also bounds every point
            // along the rendered segment, including after clumping and smoothing.
            if (nearest < 0.032f * face_scale)
                strand.motion_limit = max(0.0f, nearest - 0.0025f * face_scale);
            float length = 0.0f;
            for (uint32_t k = 0; k + 1 < k_nodes_per_strand; ++k)
            {
                strand.seg_len[k] = Vector3::Distance(pts[k], pts[k + 1]);
                length += strand.seg_len[k];
            }
            strand.mobility = smoothstep_f(0.009f, 0.047f, length / face_scale);
            strand.motion_limit = min(strand.motion_limit, length * (strand.is_flyaway ? 0.45f : 0.23f));
            return true;
        };

        // 1. Extract every connected strip from the character's hair card submeshes
        vector<ExtractedStrip> strips;
        strips.reserve(authored ? groom.scalp.size() : 6000);
        for (const auto& curve : groom.scalp)
        {
            ExtractedStrip strip{};
            strip.length = 0.0f;
            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
            {
                strip.center_head[k] = inv_aff.Point(coordinate(curve.points[k]));
                if (k)
                    strip.length += Vector3::Distance(strip.center_head[k], strip.center_head[k - 1]);
            }
            const Vector3 flow = strip.center_head[k_nodes_per_strand - 1] - strip.center_head[0];
            if (flow.LengthSquared() < 1e-10f || strip.length > 0.6f)
                continue;
            strip.flow_dir = flow.Normalized();
            strip.width_root = curve.width;
            strip.is_outer = strip.length > 0.04f;
            strip.is_bang = strip.is_outer && Vector3::Dot(strip.center_head[0] - eye_origin, m_head_fwd_local) > -0.025f;
            strips.push_back(strip);
        }
        const Vector3 eye_right_bind = Vector3::Cross(eye_up_bind, eye_forward_bind).Normalized();

        for (Render* render : hair_renders)
        {
            if (!render)
            {
                continue;
            }
            const uint32_t sub_idx = render->GetSubMeshIndex();
            if (sub_idx >= source_mesh->GetSubMeshCount())
            {
                continue;
            }
            const GeometryRange& range = source_mesh->GetSubMesh(sub_idx).root;
            if (range.vertex_count < 4 || range.index_count < 6 ||
                range.vertex_offset + range.vertex_count > bind_vertices.size() ||
                range.index_offset + range.index_count > mesh_indices.size())
            {
                continue;
            }

            if (Entity* hair_ent = render->GetEntity())
            {
                m_source_hair_entities.push_back(hair_ent);
            }
            if (authored)
                continue;

            const uint32_t v_off = range.vertex_offset;
            const uint32_t v_cnt = range.vertex_count;
            const uint32_t i_off = range.index_offset;
            const uint32_t i_cnt = range.index_count;

            vector<uint32_t> parent(v_cnt);
            iota(parent.begin(), parent.end(), 0u);

            for (uint32_t i = 0; i + 2 < i_cnt; i += 3)
            {
                const uint32_t ia = mesh_indices[i_off + i + 0];
                const uint32_t ib = mesh_indices[i_off + i + 1];
                const uint32_t ic = mesh_indices[i_off + i + 2];
                if (ia >= v_cnt || ib >= v_cnt || ic >= v_cnt)
                {
                    continue;
                }
                const uint32_t ra = uf_find(parent, ia);
                const uint32_t rb = uf_find(parent, ib);
                const uint32_t rc = uf_find(parent, ic);
                if (ra != rb) parent[rb] = ra;
                if (ra != rc) parent[rc] = ra;
            }

            unordered_map<uint32_t, vector<uint32_t>> components;
            components.reserve(6000);
            for (uint32_t v = 0; v < v_cnt; ++v)
            {
                components[uf_find(parent, v)].push_back(v);
            }

            struct Ring
            {
                Vector3 center;
                Vector3 half_side;
                float   v_coord = 0.0f;
            };

            struct RawStrip
            {
                vector<Ring> rings;
                float        total_len = 0.0f;
                float        v_min     = 0.0f;
            };

            vector<Ring> rings;
            vector<float> arc_len;
            vector<RawStrip> raw_strips;
            raw_strips.reserve(components.size());

            int votes_v0_is_root = 0;
            int votes_v1_is_root = 0;

            for (auto& kv : components)
            {
                vector<uint32_t>& verts = kv.second;
                if (verts.size() < 4)
                {
                    continue;
                }

                sort(verts.begin(), verts.end(), [&](uint32_t a, uint32_t b)
                {
                    const Vector2 uva = bind_vertices[v_off + a].get_uv();
                    const Vector2 uvb = bind_vertices[v_off + b].get_uv();
                    if (fabsf(uva.y - uvb.y) > 1e-4f)
                    {
                        return uva.y < uvb.y;
                    }
                    return uva.x < uvb.x;
                });

                const float v_min  = bind_vertices[v_off + verts.front()].get_uv().y;
                const float v_max  = bind_vertices[v_off + verts.back()].get_uv().y;
                const float v_span = max(v_max - v_min, 1e-4f);
                const float v_tol  = clamp(v_span * 0.14f, 0.002f, 0.015f);

                rings.clear();
                size_t cursor = 0;
                while (cursor < verts.size())
                {
                    const float base_v = bind_vertices[v_off + verts[cursor]].get_uv().y;
                    size_t end = cursor + 1;
                    while (end < verts.size() && fabsf(bind_vertices[v_off + verts[end]].get_uv().y - base_v) < v_tol)
                    {
                        ++end;
                    }

                    Vector3 c = Vector3::Zero;
                    for (size_t k = cursor; k < end; ++k)
                    {
                        c += bind_vertices[v_off + verts[k]].get_position();
                    }
                    c /= static_cast<float>(end - cursor);

                    Vector3 half_side = Vector3::Zero;
                    if (end - cursor >= 2)
                    {
                        const Vector3 p_left  = bind_vertices[v_off + verts[cursor]].get_position();
                        const Vector3 p_right = bind_vertices[v_off + verts[end - 1]].get_position();
                        half_side = (p_right - p_left) * 0.5f;
                    }

                    rings.push_back({ c, half_side, base_v });
                    cursor = end;
                }

                if (rings.size() < 2)
                {
                    continue;
                }

                arc_len.resize(rings.size());
                arc_len[0] = 0.0f;
                for (size_t r = 1; r < rings.size(); ++r)
                {
                    arc_len[r] = arc_len[r - 1] + Vector3::Distance(rings[r - 1].center, rings[r].center);
                }
                const float total_len = arc_len.back();
                if (total_len < 0.006f || total_len > 0.35f)
                {
                    continue;
                }

                const float y0 = Vector3::Dot(rings.front().center - skull_center_bind, eye_up_bind);
                const float y1 = Vector3::Dot(rings.back().center  - skull_center_bind, eye_up_bind);
                const float d0 = Vector3::Distance(rings.front().center, skull_center_bind);
                const float d1 = Vector3::Distance(rings.back().center,  skull_center_bind);
                const float score_v0 = (y0 - y1) * 1.5f + (d1 - d0) * 1.0f;
                if (score_v0 >= 0.0f)
                {
                    ++votes_v0_is_root;
                }
                else
                {
                    ++votes_v1_is_root;
                }

                raw_strips.push_back({ rings, total_len, v_min });
            }

            const bool flip_v_orientation = (votes_v1_is_root > votes_v0_is_root);

            uint32_t raw_idx = 0;
            for (RawStrip& rs : raw_strips)
            {
                ++raw_idx;
                rings.swap(rs.rings);
                if (flip_v_orientation)
                {
                    reverse(rings.begin(), rings.end());
                }

                arc_len.resize(rings.size());
                arc_len[0] = 0.0f;
                for (size_t r = 1; r < rings.size(); ++r)
                {
                    arc_len[r] = arc_len[r - 1] + Vector3::Distance(rings[r - 1].center, rings[r].center);
                }
                const float total_len = rs.total_len;

                ExtractedStrip strip;
                strip.length        = total_len;
                strip.width_root    = max(0.0014f, rings.front().half_side.Length() * 2.0f);
                // MetaHuman hair atlas (mh_hair_albedo.png):
                // - v in [0.00, 0.64): long crown/top/back/bang locks
                // - v in [0.64, 0.85): full-coverage short tapered side & temple hair (MUST keep 100% density!)
                // - v in [0.85, 1.00]: fine temple/sideburn/hairline strands (keep full density inside temple, feather ONLY outermost skin edge!)
                strip.is_short_side = (rs.v_min >= 0.64f && rs.v_min < 0.85f);
                strip.is_fade       = (rs.v_min >= 0.85f) || (!strip.is_short_side && total_len < 0.015f * face_scale);

                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    const float target_s = total_len * (static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1));
                    size_t seg = 0;
                    while (seg + 1 < rings.size() - 1 && arc_len[seg + 1] < target_s)
                    {
                        ++seg;
                    }
                    const float seg_len = max(arc_len[seg + 1] - arc_len[seg], 1e-6f);
                    const float alpha   = clamp((target_s - arc_len[seg]) / seg_len, 0.0f, 1.0f);

                    const Vector3 pos_bind  = Vector3::Lerp(rings[seg].center, rings[seg + 1].center, alpha);
                    const Vector3 side_bind = Vector3::Lerp(rings[seg].half_side, rings[seg + 1].half_side, alpha);

                    strip.center_head[k] = inv_aff.Point(pos_bind);
                    strip.side_head[k]   = inv_aff.Dir(side_bind);
                }

                // Pre-smooth rest curve gently while preserving the exact MetaHuman scalp-hugging contact
                for (int pass = 0; pass < 2; ++pass)
                {
                    Vector3 smoothed[k_nodes_per_strand];
                    smoothed[0] = strip.center_head[0];
                    smoothed[k_nodes_per_strand - 1] = strip.center_head[k_nodes_per_strand - 1];
                    for (uint32_t k = 1; k + 1 < k_nodes_per_strand; ++k)
                    {
                        smoothed[k] = strip.center_head[k] * 0.56f + (strip.center_head[k - 1] + strip.center_head[k + 1]) * 0.22f;
                    }
                    for (uint32_t k = 1; k + 1 < k_nodes_per_strand; ++k)
                    {
                        strip.center_head[k] = smoothed[k];
                    }
                }

                const Vector3 rel_eye = rings.back().center - eye_mid_bind;
                const float fx = Vector3::Dot(rel_eye, eye_right_bind) / max(face_scale, 0.1f);
                const float fz = Vector3::Dot(rel_eye, eye_forward_bind) / max(face_scale, 0.1f);
                const float fy = Vector3::Dot(rel_eye, eye_up_bind) / max(face_scale, 0.1f);
                strip.is_bang     = !strip.is_fade && !strip.is_short_side && (fz > 0.002f && fy > 0.010f && fy < 0.125f);
                strip.is_sideburn = (fy < 0.042f && fabsf(fx) > 0.046f && fz > -0.055f);
                strip.is_outer    = strip.is_bang || (!strip.is_fade && Vector3::Distance(rings.back().center, skull_center_bind) > 0.104f * face_scale);

                // Feather the front hairline and lower sideburn border
                // so it blends into bare skin/stubble instead of shaving the sides bare!
                const Vector3 head_rel = strip.center_head[0] - m_head_center_local;
                const float hx = fabsf(Vector3::Dot(head_rel, m_head_right_local)) / max(face_scale, 0.1f);
                const float hy = Vector3::Dot(head_rel, m_head_up_local) / max(face_scale, 0.1f);
                const float hz = Vector3::Dot(head_rel, m_head_fwd_local) / max(face_scale, 0.1f);
                const float front_edge_t = smoothstep_f(0.035f, 0.059f, hz);
                const float low_edge_t   = smoothstep_f(0.004f, -0.026f, hy);
                const float edge_t       = (hx > 0.044f && hy < 0.088f) ? max(front_edge_t, low_edge_t) : 0.0f;
                const uint32_t fseed     = raw_idx * 2654435761u + 97u;
                strip.is_edge_feather    = (edge_t > 0.15f) && (hash01(fseed + 13u) < edge_t);
                if (strip.is_fade && edge_t > 0.35f)
                {
                    const float keep_prob = 1.0f - 0.52f * smoothstep_f(0.35f, 1.0f, edge_t);
                    if (hash01(fseed) > keep_prob)
                    {
                        continue;
                    }
                }

                // The fade atlas also contains tiny hairs along the forehead.
                // Extending them in the temple direction draws vertical lines below the part.
                const bool forehead = hz > 0.038f && hx < 0.056f;
                if (forehead && (strip.is_short_side || strip.is_fade))
                {
                    strip.is_edge_feather = true;
                    strip.is_sideburn = false;
                }
                // Extend stubby 7mm temple cards smoothly along their artist down-and-back flow into sleek 1.8-2.6cm combed strands
                // so they blend seamlessly with the rest of the haircut instead of reading like a fuzzy carpet patch!
                if (m_has_skin_map && !forehead && (strip.is_fade || strip.is_short_side || strip.is_sideburn))
                {
                    Vector3 skull_out = strip.center_head[0] - m_head_center_local;
                    const float sr0 = skull_out.Length();
                    if (sr0 > 1e-4f)
                    {
                        skull_out *= (1.0f / sr0);
                        Vector3 raw_flow = strip.center_head[k_nodes_per_strand - 1] - strip.center_head[0];
                        const float raw_len = raw_flow.Length();
                        Vector3 tang = raw_flow - skull_out * Vector3::Dot(raw_flow, skull_out);
                        // Natural men's haircut temple flow: sweeps smoothly downward and slightly backward toward the ear/nape
                        const float sweep = 0.15f + 0.35f * hash01(fseed + 33u) + 0.15f * front_edge_t;
                        Vector3 groom = -m_head_up_local * 0.78f - m_head_fwd_local * sweep;
                        groom -= skull_out * Vector3::Dot(groom, skull_out);
                        if (groom.LengthSquared() > 1e-8f)
                        {
                            groom.Normalize();
                        }
                        const float alignment = Vector3::Dot(tang, groom) / max(raw_len, 1e-6f);
                        const float artist_w = smoothstep_f(0.0f, 0.8f, alignment) * 0.58f;
                        Vector3 dir_t = (tang.LengthSquared() > 1e-7f) ? (tang.Normalized() * artist_w + groom * (1.0f - artist_w)) : groom;
                        if (dir_t.LengthSquared() > 1e-8f)
                        {
                            dir_t.Normalize();
                            // Taper length naturally: sleek 1.9-2.6cm across the temple, tapering to 1.0-1.5cm at the lower sideburn tip
                            const float len_jitter = hash01(fseed + 29u);
                            const float desired_len = (hy < -0.006f)
                                ? ((0.010f + 0.005f * len_jitter) * face_scale)
                                : ((0.019f + 0.008f * len_jitter) * face_scale);
                            const float target_len = clamp(total_len, desired_len * 0.68f, desired_len * 1.16f);
                            // Trace step-by-step tangentially over the curved skull so lengthened temple strands hug the head naturally
                            Vector3 cur_p = strip.center_head[0];
                            const float step_ds = target_len / static_cast<float>(k_nodes_per_strand - 1);
                            for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                            {
                                Vector3 next_p = cur_p + dir_t * step_ds;
                                Vector3 nrel   = next_p - m_head_center_local;
                                const float nr = nrel.Length();
                                if (nr > 1e-4f)
                                {
                                    Vector3 ndir = nrel * (1.0f / nr);
                                    const float nskin = SampleHeadSkinRadiusOct(
                                        Vector3::Dot(ndir, m_head_right_local),
                                        Vector3::Dot(ndir, m_head_up_local),
                                        Vector3::Dot(ndir, m_head_fwd_local)
                                    );
                                    const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                                    const float loft = (0.00024f + 0.00120f * t) * face_scale;
                                    next_p = m_head_center_local + ndir * (nskin + loft);
                                    // Keep step tangent smoothly tangent to the curved skull
                                    dir_t -= ndir * Vector3::Dot(dir_t, ndir);
                                    if (dir_t.LengthSquared() > 1e-8f)
                                    {
                                        dir_t.Normalize();
                                    }
                                }
                                strip.center_head[k] = next_p;
                                cur_p = next_p;
                            }
                            strip.length = target_len;
                        }
                    }

                    for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                    {
                        const Vector3 rel = strip.center_head[k] - m_head_center_local;
                        const float   r   = rel.Length();
                        if (r > 1e-4f)
                        {
                            const Vector3 dir = rel * (1.0f / r);
                            const float skin_r = SampleHeadSkinRadiusOct(
                                Vector3::Dot(dir, m_head_right_local),
                                Vector3::Dot(dir, m_head_up_local),
                                Vector3::Dot(dir, m_head_fwd_local)
                            );
                            const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                            const float min_loft = (strip.is_fade ? 0.00022f : 0.00028f) + (strip.is_fade ? 0.00075f : 0.00115f) * t;
                            const float max_loft = (strip.is_fade ? 0.00180f : 0.00320f) + (strip.is_fade ? 0.00180f : 0.00260f) * t;
                            const float target_r = skin_r + min_loft * face_scale;
                            const float ceil_r   = skin_r + max_loft * face_scale;
                            const float clamped_r = clamp(r, target_r, ceil_r);
                            strip.center_head[k] = m_head_center_local + dir * clamped_r;
                        }
                    }
                }

                if (m_has_skin_map)
                {
                    // Seat floating outer scalp roots gently into the scalp (-0.18mm) without burying mid/tip shafts under temple skin
                    const Vector3 root_rel = strip.center_head[0] - m_head_center_local;
                    const float   root_r   = root_rel.Length();
                    if (root_r > 1e-4f)
                    {
                        const Vector3 rdir = root_rel * (1.0f / root_r);
                        const float rax = Vector3::Dot(rdir, m_head_right_local);
                        const float ray = Vector3::Dot(rdir, m_head_up_local);
                        const float raz = Vector3::Dot(rdir, m_head_fwd_local);
                        const float skin_r   = SampleHeadSkinRadiusOct(rax, ray, raz);
                        const float target_r = skin_r - 0.00018f;
                        const float gap      = root_r - target_r;
                        if (gap > 0.0f)
                        {
                            const float pull = min(gap, 0.008f);
                            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                            {
                                const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                                const float w = (1.0f - t) * (1.0f - t);
                                Vector3 shifted = strip.center_head[k] - rdir * (pull * w);
                                if (k > 0)
                                {
                                    const Vector3 srel = shifted - m_head_center_local;
                                    const float   sr_d = srel.Length();
                                    if (sr_d > 1e-4f)
                                    {
                                        const Vector3 sdir = srel * (1.0f / sr_d);
                                        const float local_skin = SampleHeadSkinRadiusOct(
                                            Vector3::Dot(sdir, m_head_right_local),
                                            Vector3::Dot(sdir, m_head_up_local),
                                            Vector3::Dot(sdir, m_head_fwd_local)
                                        );
                                        const float orig_r = (strip.center_head[k] - m_head_center_local).Length();
                                        const float floor_r = min(orig_r, local_skin + 0.00025f);
                                        if (sr_d < floor_r)
                                        {
                                            shifted = m_head_center_local + sdir * floor_r;
                                        }
                                    }
                                }
                                strip.center_head[k] = shifted;
                            }
                        }
                    }
                }

                Vector3 flow = strip.center_head[k_nodes_per_strand - 1] - strip.center_head[0];
                strip.flow_dir = flow.LengthSquared() > 1e-8f ? flow.Normalized() : -m_head_up_local;

                strips.push_back(strip);
            }
        }

        if (strips.empty())
        {
            return false;
        }

        // 2. Select ~400 spatially stratified physics guide strands
        vector<uint32_t> order(strips.size());
        iota(order.begin(), order.end(), 0u);
        sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b)
        {
            const float score_a = strips[a].length + (strips[a].is_bang ? 0.028f : 0.0f);
            const float score_b = strips[b].length + (strips[b].is_bang ? 0.028f : 0.0f);
            return score_a > score_b;
        });

        m_guides.clear();
        m_guides.reserve(k_max_guides);

        vector<uint8_t> picked(strips.size(), 0u);
        const float min_spacings[2] = { 0.0145f, 0.0095f };
        for (int pass = 0; pass < 2 && m_guides.size() < k_max_guides; ++pass)
        {
            const float min_d2 = min_spacings[pass] * min_spacings[pass];
            for (uint32_t idx : order)
            {
                if (picked[idx] || m_guides.size() >= k_max_guides)
                {
                    continue;
                }
                const ExtractedStrip& s = strips[idx];
                bool too_close = false;
                for (const GuideStrand& g : m_guides)
                {
                    if (Vector3::DistanceSquared(s.center_head[0], g.rest_head[0]) < min_d2)
                    {
                        const Vector3 g_flow = (g.rest_head[k_nodes_per_strand - 1] - g.rest_head[0]).Normalized();
                        if (Vector3::Dot(s.flow_dir, g_flow) > 0.45f)
                        {
                            too_close = true;
                            break;
                        }
                    }
                }
                if (too_close)
                {
                    continue;
                }

                picked[idx] = 1u;
                GuideStrand g;
                g.total_length = s.length;
                g.is_bang      = s.is_bang;
                g.is_outer     = s.is_outer;
                const uint32_t gseed = idx * 6311u + 37u;
                const float r_stiff  = hash01(gseed + 1u);
                const float r_wind   = hash01(gseed + 2u);
                const float r_phase  = hash01(gseed + 3u);
                const float len_flex = smoothstep_f(0.018f, 0.075f, s.length);
                // Per-clump natural elasticity & wind exposure variation so strong wind parts hair into layered locks (never a stiff wedge!)
                g.base_omega   = (21.5f - 8.5f * len_flex - (s.is_bang ? 1.6f : 0.0f)) * (0.89f + 0.22f * r_stiff);
                g.wind_scale   = (s.is_outer ? 1.05f : 0.68f) * (0.87f + 0.26f * r_wind);
                g.phase_offset = r_phase * k_two_pi;

                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    g.rest_head[k]       = s.center_head[k];
                    g.pos[k]             = s.center_head[k];
                    g.vel[k]             = Vector3::Zero;
                    g.rest_world[k]      = s.center_head[k];
                    g.prev_rest_world[k] = s.center_head[k];
                    g.disp_head[k]       = Vector3::Zero;
                    g.pos_head[k]        = s.center_head[k];
                }
                for (uint32_t k = 0; k + 1 < k_nodes_per_strand; ++k)
                {
                    g.seg_len[k] = max(0.001f, Vector3::Distance(g.rest_head[k], g.rest_head[k + 1]));
                }
                m_guides.push_back(g);
            }
        }

        if (m_guides.empty())
        {
            return false;
        }

        vector<Vector3> guide_flows(m_guides.size());
        for (size_t gi = 0; gi < m_guides.size(); ++gi)
        {
            const Vector3 d = m_guides[gi].rest_head[k_nodes_per_strand - 1] - m_guides[gi].rest_head[0];
            guide_flows[gi] = d.LengthSquared() > 1e-8f ? d.Normalized() : -m_head_up_local;
        }

        // 3. Smart-budget strand generation (~12,000 strands):
        //    High density (3-4 strands/strip) on visible forehead bangs & outer crown,
        //    fuller coverage (2 strands/strip) on dense inner scalp under-layer -> identical fullness at 2.65x lower vertex cost!
        m_strands.clear();
        m_strands.reserve(authored ? strips.size() : k_max_strands);

        auto find_two_guides = [&](const Vector3& root_head, const Vector3& flow_dir, uint16_t out_idx[2], float out_w[2])
        {
            float best_d0 = 1e9f;
            float best_d1 = 1e9f;
            uint16_t g0 = 0;
            uint16_t g1 = 0;

            for (size_t gi = 0; gi < m_guides.size(); ++gi)
            {
                const float flow_dot    = Vector3::Dot(flow_dir, guide_flows[gi]);
                const float dir_penalty = flow_dot < 0.30f ? 0.04f : (1.0f - flow_dot) * 0.0012f;
                const float score       = Vector3::DistanceSquared(root_head, m_guides[gi].rest_head[0]) + dir_penalty;
                if (score < best_d0)
                {
                    best_d1 = best_d0; g1 = g0;
                    best_d0 = score;   g0 = static_cast<uint16_t>(gi);
                }
                else if (score < best_d1)
                {
                    best_d1 = score;   g1 = static_cast<uint16_t>(gi);
                }
            }

            out_idx[0] = g0;
            out_idx[1] = g1;
            const float w0 = 1.0f / (sqrtf(max(best_d0, 1e-8f)) + 0.004f);
            const float w1 = 1.0f / (sqrtf(max(best_d1, 1e-8f)) + 0.004f);
            const float inv_sum = 1.0f / (w0 + w1);
            out_w[0] = w0 * inv_sum;
            out_w[1] = w1 * inv_sum;
        };

        // Every authored strip is one independent fiber, tens of thousands of them.
        if (authored && !order.empty())
        {
            vector<ChildStrand> fibers(order.size());
            vector<uint8_t> kept(order.size(), 0);
            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
            {
            for (uint32_t oi = first; oi < last; ++oi)
            {
                const uint32_t si       = order[oi];
                const ExtractedStrip& s = strips[si];
                ChildStrand fiber{};
                copy_n(s.center_head, k_nodes_per_strand, fiber.rest_head);
                fiber.width_root = clamp(s.width_root * 1.15f, 0.000035f, 0.000165f);
                // Neighboring roots share a pigment bias. Independent per-hair
                // variation alone averages out under temporal reconstruction.
                const Vector3 patch = (s.center_head[0] - eye_origin) * (175.0f / face_scale);
                const auto cell = [](float v) { return static_cast<uint32_t>(static_cast<int32_t>(floorf(v))); };
                const uint32_t seed = cell(patch.x) * 73856093u ^ cell(patch.y) * 19349663u ^ cell(patch.z) * 83492791u;
                const float tone = hash01(seed) * 0.57f + hash01(si + 17u) * 0.43f;
                fiber.melanin_col = tone < 0.39f ? 0u : (tone < 0.62f ? 1u : 2u);
                // Keep the authored diameter variation in the barbered fade. A uniform
                // screen-space minimum turns isolated fine hairs into dark wires.
                fiber.is_fade = s.width_root < 0.00008f ? 2u : 1u;
                if (fiber.is_fade == 2u && s.width_root < 0.000045f)
                    fiber.melanin_col = 3u;
                const Vector3 root = s.center_head[0] - eye_origin;
                if (Vector3::Dot(root, m_head_fwd_local) > -0.037f && Vector3::Dot(root, m_head_up_local) < 0.08f)
                {
                    fiber.width_root *= 0.8f;
                    fiber.melanin_col = (si % 3u == 0u) ? 3u : fiber.melanin_col;
                }
                if (prepare_strand(fiber))
                {
                    if (fiber.mobility > 0.0f)
                        find_two_guides(s.center_head[0], s.flow_dir, fiber.guide_idx, fiber.guide_w);
                    fibers[oi] = fiber;
                    kept[oi]   = 1;
                }
            }
            }, static_cast<uint32_t>(order.size()));
            // Compact in order, the result does not depend on how the work was split.
            for (size_t oi = 0; oi < fibers.size(); ++oi)
            {
                if (kept[oi]) m_strands.push_back(fibers[oi]);
            }
        }

        for (uint32_t oi = 0; !authored && oi < order.size() && m_strands.size() < k_max_strands - 650; ++oi)
        {
            const uint32_t si       = order[oi];
            const ExtractedStrip& s = strips[si];
            uint32_t sub_count = 5u;
            if (s.is_short_side)
            {
                // Full, rich short side/temple hair split into finer strands per card (never shaved bare, never chunky carpet!)
                sub_count = 7u;
            }
            else if (s.is_fade)
            {
                sub_count = s.is_edge_feather ? 1u : 2u;
            }
            else if (s.is_bang)
            {
                // Split front bangs into finer, staggered individual locks so the forehead hairline reads softly instead of thick triangular clumps
                sub_count = (s.width_root > 0.0065f) ? 13u : 10u;
            }
            else if (s.is_outer && s.width_root > 0.0075f)
            {
                sub_count = 7u;
            }

            uint16_t g_idx[2];
            float    g_w[2];
            find_two_guides(s.center_head[0], s.flow_dir, g_idx, g_w);

            Vector3 loft_dir = s.center_head[0] - m_head_center_local;
            loft_dir = loft_dir.LengthSquared() > 1e-8f ? loft_dir.Normalized() : m_head_up_local;

            for (uint32_t c = 0; c < sub_count && m_strands.size() < k_max_strands - 650; ++c)
            {
                const uint32_t seed = si * 1973u + c * 9277u + 17u;
                const float r0 = hash01(seed + 1u);
                const float r1 = hash01(seed + 2u);
                const float r2 = hash01(seed + 3u);
                const float r3 = hash01(seed + 4u);

                const float lane   = (sub_count == 1u)
                    ? 0.0f
                    : (-0.68f + 1.36f * (static_cast<float>(c) / static_cast<float>(sub_count - 1u)));
                const float jitter = (r0 - 0.5f) * 0.20f;
                const float u_pos  = clamp(lane + jitter, -0.88f, 0.88f);

                const float wave_amp   = (0.0005f + 0.0013f * r1) * smoothstep_f(0.014f, 0.070f, s.length);
                const float wave_phase = r2 * k_two_pi;
                // Keep fade/sideburn baby hairs slightly proud of skin so they never poke in/out like Z-fighting carpet;
                // seat main scalp locks gently (-0.20mm) into the scalp with zero floating gap
                const float root_seat = -(0.00012f + 0.00062f * r3) * face_scale;
                const float tip_loft   = (s.is_fade || s.is_short_side || s.is_sideburn) ? (0.00022f + 0.00034f * r3) : (0.00010f + 0.00045f * r3);
                float len_scale = (s.is_fade || s.is_short_side)
                    ? (0.79f + 0.21f * hash01(seed + 5u))
                    : (s.is_sideburn ? (0.82f + 0.18f * hash01(seed + 5u)) : (0.80f + 0.20f * hash01(seed + 5u)));
                if (s.is_bang)
                {
                    // Stagger bang lengths organically so individual wispy tips break up the hard toupee line across the forehead
                    len_scale *= (0.62f + 0.40f * r2) * (1.0f - 0.18f * fabsf(u_pos));
                }
                else if (s.is_sideburn)
                {
                    // Feather lower sideburn/temple margins so hair blends organically into beard stubble with zero blocky edge
                    len_scale *= (1.0f - 0.22f * fabsf(u_pos));
                }

                ChildStrand cs;
                cs.guide_idx[0] = g_idx[0];
                cs.guide_idx[1] = g_idx[1];
                cs.guide_w[0]   = g_w[0];
                cs.guide_w[1]   = g_w[1];
                if (s.is_fade)
                {
                    // Sleek, crisp individual temple & sideburn strands: fine fiber width so hair reads silky (never fuzzy carpet!)
                    cs.width_root  = (s.is_edge_feather ? (0.000105f + 0.00006f * r0) : (0.00013f + 0.00008f * r0)) * face_scale;
                    cs.melanin_col = s.is_edge_feather ? 3u : static_cast<uint8_t>(hash_u32(seed + 9u) % 3u);
                }
                else if (s.is_short_side)
                {
                    // Full-coverage short tapered side & temple hair matching the exact color, sheen & silky strand texture of the main haircut
                    cs.width_root  = (0.00013f + 0.00009f * r0) * face_scale;
                    cs.melanin_col = static_cast<uint8_t>(hash_u32(seed + 9u) % 3u);
                }
                else
                {
                    const float bang_w      = s.is_bang ? 0.66f : 1.0f;
                    const float sideburn_w  = s.is_sideburn ? 0.72f : 1.0f;
                    const float min_w       = (s.is_sideburn || s.is_bang) ? 0.00011f : 0.00020f;
                    const float max_w       = s.is_sideburn ? 0.00022f : (s.is_bang ? 0.00024f : 0.00049f);
                    const float base_w      = clamp((s.width_root / static_cast<float>(sub_count)) * 0.86f * sideburn_w * bang_w, min_w, max_w);
                    cs.width_root           = base_w * (0.86f + 0.28f * r0);
                    // Columns 0..2 are solid flicker-free main fibers; soft translucent col 3 feathers outer hairline borders & bang edges
                    const bool soft_edge = (s.is_sideburn && s.is_edge_feather) || (s.is_bang && (c == 0u || c + 1u == sub_count));
                    cs.melanin_col = soft_edge ? 3u : static_cast<uint8_t>(hash_u32(seed + 9u) % 3u);
                }
                if (s.is_edge_feather && (s.is_fade || s.is_short_side || s.is_sideburn))
                {
                    cs.melanin_col = 3u;
                    cs.width_root *= 0.72f;
                }
                cs.clump_weight = (s.is_fade || s.is_sideburn) ? (0.10f + 0.14f * r1) : (s.is_bang ? (0.18f + 0.24f * r1) : (0.28f + 0.38f * r1));
                cs.is_flyaway   = 0u;
                cs.is_sideburn  = s.is_sideburn ? 1u : 0u;
                cs.is_fade      = (s.is_fade || s.is_edge_feather) ? 1u : 0u;

                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                    const float wave = sinf(t * 4.5f + wave_phase) * wave_amp * t;
                    const bool cropped = s.is_short_side || s.is_sideburn || s.is_fade;
                    const float side_scale = u_pos * (1.0f - 0.26f * t * t);
                    const Vector3 base_pt  = Vector3::Lerp(s.center_head[0], s.center_head[k], len_scale);
                    const Vector3 side_dir = s.side_head[k].LengthSquared() > 1e-10f ? s.side_head[k].Normalized() : m_head_right_local;
                    const float loft = root_seat * (1.0f - t) + tip_loft * t;
                    // The source card width can reverse or collapse at the tip.
                    // Keep the root spread in the tangent plane for close-cropped hair.
                    Vector3 offset = s.side_head[k] * side_scale + side_dir * wave;
                    if (cropped)
                    {
                        offset = s.side_head[0] * side_scale + s.flow_dir * ((r2 - 0.5f) * 0.005f * face_scale);
                        offset -= loft_dir * Vector3::Dot(offset, loft_dir);
                    }
                    cs.rest_head[k] = base_pt + offset + loft_dir * loft;
                }
                // Ensure lateral child offset along curved temples/hairline never leaves root hovering above scalp (nor buries fade wisps underground!)
                if (m_has_skin_map && !s.is_fade && !s.is_sideburn)
                {
                    const Vector3 rrel = cs.rest_head[0] - m_head_center_local;
                    const float   rr   = rrel.Length();
                    if (rr > 1e-4f)
                    {
                        const Vector3 rdir = rrel * (1.0f / rr);
                        const float sr = SampleHeadSkinRadiusOct(
                            Vector3::Dot(rdir, m_head_right_local),
                            Vector3::Dot(rdir, m_head_up_local),
                            Vector3::Dot(rdir, m_head_fwd_local)
                        );
                        const float rgap = rr - (sr - 0.00018f);
                        if (rgap > 0.0f && rgap < 0.009f)
                        {
                            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                            {
                                const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                                const float w = (1.0f - t) * (1.0f - t);
                                cs.rest_head[k] -= rdir * (rgap * w);
                            }
                        }
                    }
                }
                if (m_has_skin_map && s.is_bang && !s.is_sideburn && !s.is_edge_feather)
                {
                    // Keep the free end above the forehead even where a source
                    // card crosses the skin or a lateral offset goes below it.
                    for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                        PushOutOfHeadLocal(cs.rest_head[k], (0.00018f + 0.00014f * k) * face_scale);
                }
                if (!prepare_strand(cs))
                {
                    continue;
                }
                m_strands.push_back(cs);

                // Fill the sparse strip above the helix from the opposite temple.
                // Mirror only short undercoat fibers and fit them to this side's skin.
                const Vector3 root = cs.rest_head[0] - m_head_center_local;
                const float y = Vector3::Dot(root, m_head_up_local) / face_scale;
                const float z = Vector3::Dot(root, m_head_fwd_local) / face_scale;
                if (m_has_skin_map && (s.is_short_side || s.is_fade) && fabsf(z) < 0.058f &&
                    y < 0.060f && y > -0.050f && m_strands.size() < k_max_strands - 650)
                {
                    ChildStrand fill = cs;
                    fill.width_root *= 0.82f;
                    for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                    {
                        Vector3 dir = cs.rest_head[k] - m_head_center_local;
                        dir -= m_head_right_local * (2.0f * Vector3::Dot(dir, m_head_right_local));
                        dir += m_head_up_local * ((r3 - 0.5f) * 0.010f * face_scale);
                        dir.Normalize();
                        const float radius = SampleHeadSkinRadiusOct(Vector3::Dot(dir, m_head_right_local),
                            Vector3::Dot(dir, m_head_up_local), Vector3::Dot(dir, m_head_fwd_local));
                        fill.rest_head[k] = m_head_center_local + dir * (radius + face_scale * (0.0003f + k * 0.00091f));
                    }
                    if (prepare_strand(fill))
                    {
                        // Rooted undercoat has no wind guide on this side.
                        fill.mobility = 0.0f;
                        m_strands.push_back(fill);
                    }
                }
            }
        }

        // 4. Add fine wispy silhouette flyaways along outer crown & bangs to soften the outer hair edge
        uint32_t flyaways_added = 0;
        for (uint32_t idx : order)
        {
            if (authored || flyaways_added >= 880 || m_strands.size() >= k_max_strands)
            {
                break;
            }
            const ExtractedStrip& s = strips[idx];
            if (s.length < 0.022f || s.is_sideburn || s.is_fade)
            {
                continue;
            }
            // Exclude flyaways around the ear/temple rim so stray spikes never poke sideways out past the ears
            const Vector3 rel_fly = s.center_head[0] - m_head_center_local;
            const float   fly_x   = fabsf(Vector3::Dot(rel_fly, m_head_right_local));
            const float   fly_y   = Vector3::Dot(rel_fly, m_head_up_local);
            const float   fly_z   = Vector3::Dot(rel_fly, m_head_fwd_local);
            if (fly_x > 0.048f && fly_y < 0.068f && fly_z > -0.060f)
            {
                continue;
            }
            const uint32_t seed = idx * 8191u + 997u;
            if (!s.is_bang && hash01(seed) > 0.34f)
            {
                continue;
            }

            uint16_t g_idx[2];
            float    g_w[2];
            find_two_guides(s.center_head[0], s.flow_dir, g_idx, g_w);

            Vector3 loft_dir = s.center_head[0] - m_head_center_local;
            loft_dir = loft_dir.LengthSquared() > 1e-8f ? loft_dir.Normalized() : m_head_up_local;

            const float r0 = hash01(seed + 11u);
            const float r1 = hash01(seed + 13u);
            const float r2 = hash01(seed + 17u);

            ChildStrand fly;
            fly.guide_idx[0] = g_idx[0];
            fly.guide_idx[1] = g_idx[1];
            fly.guide_w[0]   = 0.85f;
            fly.guide_w[1]   = 0.15f;
            fly.width_root   = 0.00010f + 0.00008f * r0;
            fly.clump_weight = 0.10f;
            fly.melanin_col  = (r0 > 0.42f) ? 2u : 1u;
            fly.is_flyaway   = 1u;
            fly.is_fade      = 0u;

            const float loft_h   = 0.0004f + 0.0009f * r1;
            const float side_off = (r0 - 0.5f) * 0.78f;
            const float curl_amp = 0.0010f + 0.0012f * r2;
            const float phase    = r2 * k_two_pi;

            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
            {
                const float t = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                const Vector3 side_dir = s.side_head[k].LengthSquared() > 1e-10f ? s.side_head[k].Normalized() : m_head_right_local;
                const float curl = sinf(t * 5.0f + phase) * curl_amp * t * t;
                const float loft = -0.00025f * (1.0f - t) + loft_h * t * t;
                fly.rest_head[k] = s.center_head[k] + s.side_head[k] * side_off + side_dir * curl + loft_dir * loft;
            }
            if (!prepare_strand(fly))
            {
                continue;
            }
            m_strands.push_back(fly);
            ++flyaways_added;
        }

        if (m_strands.empty())
        {
            return false;
        }

        CreateDynamicMesh();
        if (!groom.face.empty())
        {
            auto key = [](Vector3 v)
            {
                return make_tuple(v.x, v.y, v.z);
            };
            map<tuple<float, float, float>, uint32_t> lookup;
            for (Render* render : head_skin_renders)
            {
                if (!render || render->GetSubMeshIndex() >= source_mesh->GetSubMeshCount())
                    continue;
                const auto& range = source_mesh->GetSubMesh(render->GetSubMeshIndex()).root;
                for (uint32_t i = range.vertex_offset; i < range.vertex_offset + range.vertex_count && i < bind_vertices.size(); ++i)
                    lookup.emplace(key(bind_vertices[i].get_position()), i);
            }
            for (size_t i = 0; i < groom.face.size(); ++i)
            {
                const FaceCurve& face = groom.face[i];
                FaceAnchor anchor{};
                Vector3 bind_point = Vector3::Zero;
                Vector3 bind_normal = Vector3::Zero;
                bool matched = true;
                for (uint32_t j = 0; j < 3; ++j)
                {
                    const Vector3 p = coordinate(face.triangle[j]);
                    auto it = lookup.find(key(p));
                    if (it == lookup.end())
                    {
                        matched = false;
                        break;
                    }
                    anchor.vertex[j] = it->second;
                    anchor.weight[j] = face.weights[j];
                    bind_point += p * face.weights[j];
                    bind_normal += bind_vertices[it->second].get_normal() * face.weights[j];
                }
                if (!matched)
                    continue;
                anchor.rest = inv_aff.Point(bind_point);
                BrowStrand bs;
                const bool brow = i < groom.brows;
                const bool lash = i >= groom.face.size() - groom.lashes;
                bs.width_root = brow ? clamp(face.width * 2.8f, 0.000074f, 0.000105f) : clamp(face.width * 2.0f, 0.00004f, 0.000064f);
                if (lash)
                    bs.width_root = 0.000085f;
                bs.melanin_col = (brow || lash) ? 0u : 1u;
                bs.is_perimeter = brow ? 0u : 1u;
                for (uint32_t k = 0; k < k_nodes_per_brow; ++k)
                    bs.rest_head[k] = inv_aff.Point(coordinate(face.points[k]));
                if (bind_normal.LengthSquared() < 1e-8f)
                    bind_normal = bind_vertices[anchor.vertex[0]].get_normal();
                bs.normal_head = inv_aff.Dir(bind_normal).Normalized();
                anchor.normal = bs.normal_head;
                m_face_anchors.push_back(anchor);
                m_brow_strands.push_back(bs);
            }
            SP_LOG_INFO("Groom bound %u of %u facial fibers", static_cast<uint32_t>(m_face_anchors.size()), static_cast<uint32_t>(groom.face.size()));
            if (m_face_anchors.size() < groom.face.size() * 0.98f)
            {
                m_face_anchors.clear();
                m_brow_strands.clear();
            }
            else
            {
                for (const auto* group : { &eyebrow_renders, &beard_renders, &upper_lashes, &lower_lashes })
                {
                    if ((group == &upper_lashes || group == &lower_lashes) && !groom.lashes)
                        continue;
                    for (Render* render : *group)
                        if (render && render->GetEntity())
                            m_source_brow_entities.push_back(render->GetEntity());
                }
                CreateBrowDynamicMesh();
            }
        }
        if (m_brow_strands.empty())
            BuildEyebrowStrands(source_mesh, bind_vertices, eyebrow_renders, head_skin_renders, inv_head_bind, eye_mid_bind, eye_right_bind, eye_up_bind, eye_forward_bind, face_scale);
        m_built         = true;
        m_has_sim_state = false;
        m_ribbons_dirty = true;
        m_brow_dirty    = true;
        SyncSourceHairVisibility();

        SP_LOG_INFO("StrandHair built: %u physics guides, %u 3D strands (%u vertices) from %u source strips (octahedral skin map=%s)",
            static_cast<uint32_t>(m_guides.size()),
            static_cast<uint32_t>(m_strands.size()),
            static_cast<uint32_t>(m_vertices.size()),
            static_cast<uint32_t>(strips.size()),
            m_has_skin_map ? "exact" : "fallback");

        return true;
    }

    void StrandHair::ResetToRest(const Matrix& head_to_world)
    {
        if (!m_built)
        {
            return;
        }
        const FastAffine fwd_aff = FastAffine::FromMatrix(head_to_world);
        for (GuideStrand& g : m_guides)
        {
            for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
            {
                const Vector3 pw = fwd_aff.Point(g.rest_head[k]);
                g.rest_world[k]      = pw;
                g.prev_rest_world[k] = pw;
                g.pos[k]             = pw;
                g.vel[k]             = Vector3::Zero;
                g.disp_head[k]       = Vector3::Zero;
                g.pos_head[k]        = g.rest_head[k];
            }
        }
        m_prev_head_pos_world = fwd_aff.Point(m_head_center_local);
        m_has_sim_state = true;
        m_ribbons_dirty = true;
    }

    void StrandHair::StepAndUpload(const Matrix& head_to_world, float delta_time, const BrowExpressionPose& brow_pose)
    {
        if (!m_built || !m_enabled || !m_strand_render || m_strands.empty())
        {
            return;
        }

        SP_PROFILE_CPU_START("strand_hair_total");

        const float dt = clamp(delta_time > 0.0f ? delta_time : (1.0f / 60.0f), 1.0f / 240.0f, 1.0f / 25.0f);
        m_clock += dt;

        Vector3 head_scale, head_pos;
        Quaternion head_rot;
        head_to_world.Decompose(head_scale, head_rot, head_pos);
        m_strand_entity->SetPosition(head_pos);
        m_strand_entity->SetRotation(head_rot);
        m_strand_entity->SetScale(head_scale);
        if (m_brow_entity)
        {
            m_brow_entity->SetPosition(head_pos);
            m_brow_entity->SetRotation(head_rot);
            m_brow_entity->SetScale(head_scale);
        }

        const FastAffine fwd_aff = FastAffine::FromMatrix(head_to_world);
        const FastAffine inv_aff = FastAffine::FromMatrix(head_to_world.Inverted());
        const Vector3 head_center_world = fwd_aff.Point(m_head_center_local);

        if (!m_has_sim_state || Vector3::DistanceSquared(head_center_world, m_prev_head_pos_world) > 0.16f)
        {
            ResetToRest(head_to_world);
        }
        const float head_move_d2 = Vector3::DistanceSquared(head_center_world, m_prev_head_pos_world);
        m_prev_head_pos_world = head_center_world;

        // Refresh world culling bounds only when head moved > 1 cm (avoids spatial tree churn every frame)
        if (m_ribbons_dirty || Vector3::DistanceSquared(head_center_world, m_last_bounds_center) > 0.0001f)
        {
            const Vector3 pad(0.30f, 0.30f, 0.30f);
            const BoundingBox head_box(head_center_world - pad, head_center_world + pad);
            m_strand_render->SetBoundingBoxOverride(head_box);
            if (m_brow_render)
            {
                m_brow_render->SetBoundingBoxOverride(head_box);
            }
            m_last_bounds_center = head_center_world;
        }

        // Exact anatomical world-space head-up axis & true bind-vertical axis (0 phantom tilt when standing upright!)
        Vector3 head_up_w = fwd_aff.Dir(m_head_up_local);
        head_up_w = head_up_w.LengthSquared() > 1e-6f ? head_up_w.Normalized() : Vector3::Up;
        Vector3 rest_up_w = fwd_aff.Dir(m_rest_up_local);
        rest_up_w = rest_up_w.LengthSquared() > 1e-6f ? rest_up_w.Normalized() : Vector3::Up;

        // Live environment wind + realistic organic gust-and-lull envelope (NEVER steady frozen horizontal hold!)
        const Vector3 env_wind_raw = Environment::GetWind();
        const float   env_speed    = env_wind_raw.Length();
        const Vector3 env_dir      = env_speed > 1e-4f ? (env_wind_raw / env_speed) : Vector3::Right;
        const Vector3 wind_perp    = Vector3::Cross(Vector3::Up, env_dir).LengthSquared() > 1e-4f
            ? Vector3::Cross(Vector3::Up, env_dir).Normalized()
            : Vector3::Forward;

        // The scene supplies gusts. Add only small correlated fluctuations.
        const float gust_scalar = 0.96f + 0.07f * sinf(m_clock * 1.45f) + 0.04f * sinf(m_clock * 3.10f + 1.3f);

        // Realistic, non-excessive hair gravity that 100% preserves his sculpted haircut:
        // - Upright standing (including subtle idle breathing/posture up to ~10 deg): EXACTLY 0 static sag!
        // - Deliberate head tilt/nod (> 10 deg): gentle, styled-hair gravity shift (capped at 0.38G so hair keeps its haircut!)
        // - When wind lifts hair ABOVE rest height, gravity pulls lifted strands back down (ZERO horizontal feedback loop!)
        // - Wet hair in Rainstorm adds moderate damp weight (-1.1 m/s^2)
        const Vector3 tilt_delta        = Vector3(0.0f, -1.0f, 0.0f) + rest_up_w;
        const float   tilt_sin          = tilt_delta.Length();
        const float   tilt_weight       = smoothstep_f(0.18f, 0.55f, tilt_sin) * 0.38f; // deadzone < ~10 deg, max 0.38G on full tilt
        const Vector3 base_tilt_gravity = (tilt_sin > 1e-5f) ? (tilt_delta * (9.81f * tilt_weight / tilt_sin)) : Vector3::Zero;
        const Vector3 wet_droop         = Vector3(0.0f, -1.10f * m_wetness, 0.0f);
        const Vector3 base_gravity      = (base_tilt_gravity + wet_droop) * m_gravity_scale;
        const float   dynamic_grav_mag  = 9.81f * m_gravity_scale;

        // Adaptive substeps: 2 when calm, 3 during active wind/motion (unconditionally stable implicit Euler)
        const int   k_substeps    = (env_speed > 0.5f || head_move_d2 > 1e-6f) ? 3 : 2;
        const float sub_dt        = dt / static_cast<float>(k_substeps);
        const float sub_dt2       = sub_dt * sub_dt;
        const float inv_dt        = 1.0f / dt;
        const float inv_sub_dt    = 1.0f / sub_dt;
        const float stiff_scale   = clamp(m_stiffness / 0.42f, 0.25f, 2.2f);
        const float wet_omega_s   = 1.0f - 0.24f * m_wetness;
        const float wet_wind_damp = 1.0f - 0.36f * m_wetness;
        // Weighted underdamped ratio (0.64 dry gives lively inertial sway, wind ripple & gust/lull bounce; 0.90 wet hangs heavy)
        const float zeta          = 0.64f + 0.26f * m_wetness;
        const float skin_friction = 0.26f + 0.24f * m_wetness;

        // 1. Parallel XPBD world-space physics across all ~400 guides
        SP_PROFILE_CPU_START("strand_hair_sim");
        atomic<uint32_t> any_guide_active = 0u;
        const uint32_t guide_count = static_cast<uint32_t>(m_guides.size());

        ThreadPool::ParallelLoop([&](uint32_t g_start, uint32_t g_end)
        {
            uint32_t local_active = 0u;

            for (uint32_t gi = g_start; gi < g_end; ++gi)
            {
                GuideStrand& g = m_guides[gi];
                Vector3 prev_disp[k_nodes_per_strand];
                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    prev_disp[k]         = g.disp_head[k];
                    g.prev_rest_world[k] = g.rest_world[k];
                    g.rest_world[k]      = fwd_aff.Point(g.rest_head[k]);
                }

                const Vector3 root_out = g.rest_world[0] - head_center_world;
                const Vector3 root_dir = root_out.LengthSquared() > 1e-8f ? root_out.Normalized() : Vector3::Up;
                const float windward   = Vector3::Dot(root_dir, -env_dir);
                const float shelter    = 0.48f + 0.52f * smoothstep_f(-0.70f, 0.45f, windward);
                const float bang_boost = g.is_bang ? 1.25f : 1.0f;

                Vector3 v_head_node[k_nodes_per_strand];
                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    Vector3 vh = (g.rest_world[k] - g.prev_rest_world[k]) * inv_dt;
                    const float vhl = vh.Length();
                    if (vhl > 4.5f)
                    {
                        vh *= (4.5f / vhl);
                    }
                    v_head_node[k] = vh;
                }

                Vector3 rest_step[k_nodes_per_strand];
                Vector3 p_pred[k_nodes_per_strand];
                Vector3 skin_n_w[k_nodes_per_strand];
                bool    hit_skin[k_nodes_per_strand];

                for (int step = 0; step < k_substeps; ++step)
                {
                    const float s_frac = static_cast<float>(step + 1) / static_cast<float>(k_substeps);
                    const float t_sim  = m_clock - dt + sub_dt * static_cast<float>(step + 1);

                    for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                    {
                        rest_step[k] = Vector3::Lerp(g.prev_rest_world[k], g.rest_world[k], s_frac);
                    }

                    g.pos[0]    = rest_step[0];
                    g.vel[0]    = v_head_node[0];
                    p_pred[0]   = rest_step[0];
                    hit_skin[0] = false;

                    for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                    {
                        const float frac = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);

                        // Dynamic gravity ONLY pulls back hair actively lifted ABOVE its sculpted rest height
                        // (zero horizontal-displacement feedback so his hairstyle NEVER collapses!)
                        const float lift_above_rest = max(0.0f, g.pos[k].y - rest_step[k].y);
                        const float dyn_grav_w      = clamp(lift_above_rest * 52.0f, 0.0f, 0.55f);
                        Vector3 a_ext = (base_gravity + Vector3(0.0f, -dynamic_grav_mag * dyn_grav_w, 0.0f)) * (0.25f + 0.75f * frac);

                        if (env_speed > 0.05f && m_wind_response > 0.001f)
                        {
                            const float proj_along = Vector3::Dot(g.pos[k], env_dir);
                            const float proj_cross = Vector3::Dot(g.pos[k], wind_perp);
                            const float proj_up    = g.pos[k].y;

                            // Spatially coherent traveling gusts + per-clump phase-varied eddies + gentle high-wind saturation so hair parts into layered locks
                            const float eff_speed   = env_speed / sqrtf(1.0f + env_speed * env_speed / 64.0f);
                            const float wave_a      = sinf(proj_along * 5.0f + g.phase_offset * 0.65f - t_sim * (2.2f + env_speed * 0.16f));
                            const float wave_b      = sinf((proj_along * 0.65f + proj_cross * 0.76f) * 8.0f + g.phase_offset - t_sim * (3.8f + env_speed * 0.22f));
                            const float swirl_lat   = sinf(proj_up * 8.5f + proj_along * 5.5f + g.phase_offset * 1.15f - t_sim * (3.1f + env_speed * 0.16f));
                            const float tip_flutter = sinf(proj_cross * 18.0f + proj_along * 10.0f + g.phase_offset * 1.4f - t_sim * (13.0f + env_speed * 0.38f)) * frac * frac * gust_scalar;

                            const float local_gust = clamp(gust_scalar * (0.95f + 0.10f * wave_a + 0.06f * wave_b), 0.12f, 1.35f);
                            const float eddy_lat   = (swirl_lat * (0.09f + 0.06f * (1.0f - shelter)) + tip_flutter * 0.08f) * eff_speed;
                            const float turb_vert  = (wave_b * 0.065f + tip_flutter * 0.05f) * eff_speed * shelter * (1.0f - 0.70f * m_wetness);

                            Vector3 local_wind =
                                (env_dir * eff_speed) * (shelter * local_gust) +
                                wind_perp             * eddy_lat +
                                Vector3::Up           * turb_vert;

                            // Deflect airflow tangentially around the solid skull so wind streams OVER the head instead of driving strands into bone
                            Vector3 skull_out_w = g.pos[k] - head_center_world;
                            const float so_l2 = skull_out_w.LengthSquared();
                            if (so_l2 > 1e-8f)
                            {
                                skull_out_w *= (1.0f / sqrtf(so_l2));
                                const float wind_inward = Vector3::Dot(local_wind, skull_out_w);
                                if (wind_inward < 0.0f)
                                {
                                    local_wind -= skull_out_w * (wind_inward * 0.94f);
                                }
                            }

                            const Vector3 v_rel_air = local_wind - g.vel[k];
                            Vector3 seg_t = g.pos[k] - g.pos[k - 1];
                            seg_t = seg_t.LengthSquared() > 1e-8f ? seg_t.Normalized() : -head_up_w;

                            const Vector3 v_par  = seg_t * Vector3::Dot(v_rel_air, seg_t);
                            const Vector3 v_perp = v_rel_air - v_par;

                            const float v_perp_len = min(v_perp.Length(), 22.0f);
                            const float v_par_len  = min(v_par.Length(), 22.0f);
                            const float expose     = (0.14f + 0.88f * frac * frac) * m_wind_response * bang_boost * g.wind_scale * wet_wind_damp;
                            const Vector3 drag =
                                v_perp * ((1.24f + 0.065f * v_perp_len) * expose) +
                                v_par  * ((0.22f + 0.026f * v_par_len) * expose);
                            a_ext += drag;
                        }

                        const float a_len = a_ext.Length();
                        if (a_len > 95.0f)
                        {
                            a_ext *= (95.0f / a_len);
                        }

                        // Local-chain rest curvature target
                        const Vector3 rest_seg_w   = rest_step[k] - rest_step[k - 1];
                        const Vector3 local_target = g.pos[k - 1] + rest_seg_w;
                        const float   global_mix   = (k == 1) ? 0.75f : (0.22f + 0.34f * (1.0f - frac) * (1.0f - frac));
                        const Vector3 x_target     = Vector3::Lerp(local_target, rest_step[k], global_mix);

                        // Unconditionally-stable implicit Euler damped spring relative to live head velocity
                        const float root_stiff = (k == 1) ? 1.35f : (1.02f - 0.48f * frac);
                        const float omega      = max(4.2f, g.base_omega * root_stiff * stiff_scale * wet_omega_s);
                        const float k_s        = omega * omega;
                        const float c_d        = 2.0f * zeta * omega;
                        const float denom      = 1.0f + c_d * sub_dt + k_s * sub_dt2;

                        const Vector3 err       = g.pos[k] - x_target;
                        const Vector3 v_rel     = g.vel[k] - v_head_node[k];
                        const Vector3 v_rel_new = (v_rel + (a_ext - err * k_s) * sub_dt) / denom;

                        g.vel[k]    = v_head_node[k] + v_rel_new;
                        g.pos[k]   += g.vel[k] * sub_dt;
                        p_pred[k]   = g.pos[k];
                        hit_skin[k] = false;
                    }

                    // Follow-the-Leader inextensibility + watertight octahedral skull collision (nodes + segment midpoints)
                    const int ftl_iters = (env_speed > 0.05f) ? 3 : 2;
                    for (int iter = 0; iter < ftl_iters; ++iter)
                    {
                        for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                        {
                            Vector3 diff = g.pos[k] - g.pos[k - 1];
                            const float len = diff.Length();
                            if (len > 1e-6f)
                            {
                                g.pos[k] = g.pos[k - 1] + diff * (g.seg_len[k - 1] / len);
                            }
                            else
                            {
                                g.pos[k] = g.pos[k - 1] - head_up_w * g.seg_len[k - 1];
                            }

                            const float frac      = static_cast<float>(k) / static_cast<float>(k_nodes_per_strand - 1);
                            Vector3 p_local       = inv_aff.Point(g.pos[k]);
                            const float move_dist = Vector3::Distance(p_local, g.rest_head[k]);
                            // Only engage full dynamic skull push once a strand genuinely moves away from its artist-fitted rest contour
                            const float move_t    = smoothstep_f(0.0012f, 0.0055f, move_dist);
                            // Dynamic chord-sagitta + ribbon-width clearance so neither nodes nor chords dip into the skull
                            const float margin    = (0.00030f + 0.00050f * frac) + move_t * (0.0018f + 0.0015f * frac);
                            Vector3 n_local       = Vector3::Up;
                            bool pushed           = false;

                            if (move_t > 0.02f && PushOutOfHeadLocal(p_local, margin, &n_local))
                            {
                                pushed = true;
                            }

                            // Segment midpoint guard: prevents straight chords from cutting across convex forehead/temple curvature
                            if (move_t > 0.02f)
                            {
                                const Vector3 prev_local = inv_aff.Point(g.pos[k - 1]);
                                Vector3 mid_local        = (prev_local + p_local) * 0.5f;
                                Vector3 mid_pushed       = mid_local;
                                Vector3 mid_n            = Vector3::Up;
                                if (PushOutOfHeadLocal(mid_pushed, margin * 0.85f, &mid_n))
                                {
                                    p_local += (mid_pushed - mid_local) * 1.45f;
                                    PushOutOfHeadLocal(p_local, margin, &n_local);
                                    pushed = true;
                                }
                            }

                            if (pushed)
                            {
                                g.pos[k]    = fwd_aff.Point(p_local);
                                hit_skin[k] = true;
                                Vector3 nw  = fwd_aff.Dir(n_local);
                                skin_n_w[k] = nw.LengthSquared() > 1e-8f ? nw.Normalized() : Vector3::Up;
                            }
                        }
                    }

                    // Müller FTL velocity coupling + Coulomb tangential forehead skin friction
                    for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                    {
                        const Vector3 corr_vel = (g.pos[k] - p_pred[k]) * inv_sub_dt;
                        g.vel[k] += corr_vel * 0.40f;

                        if (hit_skin[k])
                        {
                            Vector3 v_rel = g.vel[k] - v_head_node[k];
                            const float vn = Vector3::Dot(v_rel, skin_n_w[k]);
                            if (vn < 0.0f)
                            {
                                v_rel -= skin_n_w[k] * vn;
                            }
                            v_rel *= (1.0f - skin_friction);
                            g.vel[k] = v_head_node[k] + v_rel;
                        }

                        Vector3 v_rel = g.vel[k] - v_head_node[k];
                        const float vr_len = v_rel.Length();
                        if (vr_len > 3.5f)
                        {
                            g.vel[k] = v_head_node[k] + v_rel * (3.5f / vr_len);
                        }
                    }
                }

                // Convert final guide pose to head-local space ONCE (400 guides instead of 12,000 children!)
                g.pos_head[0]  = g.rest_head[0];
                g.disp_head[0] = Vector3::Zero;
                for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                {
                    const Vector3 ph = inv_aff.Point(g.pos[k]);
                    g.pos_head[k]    = ph;
                    g.disp_head[k]   = ph - g.rest_head[k];
                    if (Vector3::DistanceSquared(g.disp_head[k], prev_disp[k]) > 1.0e-9f)
                    {
                        local_active = 1u;
                    }
                }
            }

            if (local_active)
            {
                any_guide_active.store(1u, memory_order_relaxed);
            }
        }, guide_count);
        SP_PROFILE_CPU_END();

        // Camera position transformed ONCE into head-local space
        Vector3 cam_pos_world = head_center_world + Vector3(0.0f, 0.0f, 1.3f);
        if (Camera* cam = World::GetCamera())
        {
            if (Entity* cam_ent = cam->GetEntity())
            {
                cam_pos_world = cam_ent->GetPosition();
            }
        }
        const Vector3 cam_head = inv_aff.Point(cam_pos_world);

        UpdateEyebrowRibbons(cam_head, brow_pose);

        // If hair is completely settled in calm air and camera hasn't shifted significantly relative to the head,
        // skip ribbon expansion & GPU upload completely (m_strand_entity transform still tracks head breathing/motion at 0.00ms!)
        const bool cam_moved = Vector3::DistanceSquared(cam_head, m_last_cam_head) > 0.0004f; // ~2 cm relative shift
        if (!m_ribbons_dirty && env_speed < 0.05f && !any_guide_active.load(memory_order_relaxed) && !cam_moved)
        {
            SP_PROFILE_CPU_END();
            return;
        }
        m_last_cam_head = cam_head;
        m_ribbons_dirty = false;

        // 2. Parallel head-local child strand ribbon expansion (ZERO per-vertex matrix transforms, ZERO powf/trig, precomputed tables!)
        SP_PROFILE_CPU_START("strand_hair_ribbons");
        const uint32_t strand_count = static_cast<uint32_t>(m_strands.size());
        const float wet_clump       = 0.56f * m_wetness;
        const Vector3 head_center_l = m_head_center_local;
        const Vector3 head_up_l     = m_head_up_local;
        const Vector3 head_right_l  = m_head_right_local;
        const bool check_skin_active = (env_speed > 0.05f || any_guide_active.load(memory_order_relaxed) != 0u);

        // Precomputed 6-node taper & AA-floor fade tables (eliminates 60,000 powf/smoothstep calls per frame!)
        constexpr float k_t_node[k_nodes_per_strand]   = { 0.0f, 0.2f, 0.4f, 0.6f, 0.8f, 1.0f };
        constexpr float k_hw_scale[k_nodes_per_strand] = { 0.1000f, 0.4650f, 0.4050f, 0.3000f, 0.1500f, 0.0f };
        constexpr float k_aa_fade[k_nodes_per_strand]  = { 0.1500f, 1.0000f, 0.9277f, 0.5250f, 0.0977f, 0.0f };
        constexpr float k_inv_edge_n                   = 0.962964f; // 1 / sqrt(1 + 0.28^2)

        ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
        {
            Vector3 pts[k_nodes_per_strand];
            Vector3 smooth_pts[k_nodes_per_strand];

            for (uint32_t s = start; s < end; ++s)
            {
                const ChildStrand& cs = m_strands[s];
                const GuideStrand& g0 = m_guides[cs.guide_idx[0]];
                const GuideStrand& g1 = m_guides[cs.guide_idx[1]];
                const float w0 = cs.guide_w[0];
                const float w1 = cs.guide_w[1];

                // Short temple fibers must not inherit the excursion of a long guide.
                const float mobility = cs.mobility;
                pts[0] = cs.rest_head[0];
                float max_disp2 = 0.0f;

                for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                {
                    if (mobility == 0.0f)
                    {
                        pts[k] = cs.rest_head[k];
                        continue;
                    }
                    const float t = k_t_node[k];
                    const Vector3 disp = (g0.disp_head[k] * w0 + g1.disp_head[k] * w1) * mobility;
                    const float d2 = disp.LengthSquared();
                    if (d2 > max_disp2)
                    {
                        max_disp2 = d2;
                    }
                    Vector3 p = cs.rest_head[k] + disp;

                    const float clump_t = min(mobility * cs.clump_weight * wet_clump * t * t, 0.72f);
                    p = Vector3::Lerp(p, g0.pos_head[k], clump_t);

                    Vector3 seg_d = p - pts[k - 1];
                    const float seg_l2 = seg_d.LengthSquared();
                    if (seg_l2 > 1e-12f)
                    {
                        p = pts[k - 1] + seg_d * (cs.seg_len[k - 1] / sqrtf(seg_l2));
                    }

                    if (check_skin_active && (d2 > 1e-8f || clump_t > 0.02f))
                    {
                        const float move_t = smoothstep_f(0.0012f, 0.0055f, sqrtf(d2));
                        const float margin = (0.00030f + 0.00050f * t) + move_t * (0.0018f + 0.0015f * t);
                        if (move_t > 0.02f)
                        {
                            PushOutOfHeadLocal(p, margin);
                            Vector3 mid_local  = (pts[k - 1] + p) * 0.5f;
                            Vector3 mid_pushed = mid_local;
                            if (PushOutOfHeadLocal(mid_pushed, margin * 0.85f))
                            {
                                p += (mid_pushed - mid_local) * 1.45f;
                                PushOutOfHeadLocal(p, margin);
                            }
                        }
                    }

                    pts[k] = p;
                }

                if (max_disp2 > 1e-6f)
                {
                    smooth_pts[0] = pts[0];
                    smooth_pts[k_nodes_per_strand - 1] = pts[k_nodes_per_strand - 1];
                    for (uint32_t k = 1; k + 1 < k_nodes_per_strand; ++k)
                    {
                        Vector3 sp = pts[k] * 0.64f + (pts[k - 1] + pts[k + 1]) * 0.18f;
                        const float move_t = smoothstep_f(0.0012f, 0.0055f, Vector3::Distance(sp, cs.rest_head[k]));
                        const float margin = (0.00030f + 0.00050f * k_t_node[k]) + move_t * (0.0018f + 0.0015f * k_t_node[k]);
                        if (move_t > 0.02f)
                        {
                            PushOutOfHeadLocal(sp, margin);
                        }
                        smooth_pts[k] = sp;
                    }
                    for (uint32_t k = 1; k + 1 < k_nodes_per_strand; ++k)
                    {
                        pts[k] = smooth_pts[k];
                    }
                }

                if (mobility > 0.0f)
                {
                    for (uint32_t k = 1; k < k_nodes_per_strand; ++k)
                    {
                        const Vector3 delta = pts[k] - cs.rest_head[k];
                        const float limit = cs.motion_limit * k_t_node[k];
                        pts[k] = cs.rest_head[k] + delta * (limit / sqrtf(limit * limit + delta.LengthSquared() + 1e-14f));
                    }
                }

                // Compute view_dir & cam_dist ONCE per 5cm strand (eliminates 60,000 redundant sqrtf + divides/frame!)
                const Vector3 to_cam   = cam_head - pts[2];
                const float cam_dist   = max(to_cam.Length(), 0.05f);
                const Vector3 view_dir = to_cam * (1.0f / cam_dist);
                const float aa_base    = cam_dist * (cs.is_fade == 2u ? 0.000033f : cs.is_fade ? 0.00007f : ((cs.is_flyaway || cs.is_sideburn) ? 0.00008f : 0.000135f));

                const uint32_t v_base = s * (k_nodes_per_strand * 2);

                for (uint32_t k = 0; k < k_nodes_per_strand; ++k)
                {
                    Vector3 tangent;
                    if (k == 0)
                    {
                        tangent = pts[1] - pts[0];
                    }
                    else if (k + 1 == k_nodes_per_strand)
                    {
                        tangent = pts[k] - pts[k - 1];
                    }
                    else
                    {
                        tangent = pts[k + 1] - pts[k - 1];
                    }
                    const float tan_l2 = tangent.LengthSquared();
                    tangent = tan_l2 > 1e-10f ? (tangent * (1.0f / sqrtf(tan_l2))) : -head_up_l;

                    Vector3 right = Vector3::Cross(tangent, view_dir);
                    float right_l2 = right.LengthSquared();
                    if (right_l2 < 1e-6f)
                    {
                        right = Vector3::Cross(tangent, head_up_l);
                        right_l2 = right.LengthSquared();
                        if (right_l2 < 1e-6f)
                        {
                            right = head_right_l;
                            right_l2 = 1.0f;
                        }
                    }
                    right *= (1.0f / sqrtf(right_l2));

                    const float half_w = (k + 1 < k_nodes_per_strand)
                        ? max(cs.width_root * k_hw_scale[k], aa_base * k_aa_fade[k])
                        : 0.0f;

                    Vector3 skull_out = pts[k] - head_center_l;
                    const float sk_l2 = skull_out.LengthSquared();
                    skull_out = sk_l2 > 1e-8f ? (skull_out * (1.0f / sqrtf(sk_l2))) : head_up_l;

                    Vector3 ribbon_n = Vector3::Cross(right, tangent);
                    const float rn_l2 = ribbon_n.LengthSquared();
                    ribbon_n = rn_l2 > 1e-8f ? (ribbon_n * (1.0f / sqrtf(rn_l2))) : skull_out;
                    if (Vector3::Dot(ribbon_n, view_dir) < 0.0f)
                    {
                        ribbon_n = -ribbon_n;
                    }

                    // Keep macro hair shading normal pointing smoothly outward with the skull even on short steep temple strands
                    Vector3 base_n = skull_out * 0.78f + ribbon_n * 0.22f;
                    const float tan_align = fabsf(Vector3::Dot(skull_out, tangent));
                    if (tan_align < 0.80f)
                    {
                        base_n -= tangent * (Vector3::Dot(base_n, tangent) * (1.0f - smoothstep_f(0.55f, 0.80f, tan_align)));
                    }
                    if (Vector3::Dot(base_n, skull_out) < 0.25f)
                    {
                        base_n = skull_out * 0.85f + ribbon_n * 0.15f;
                    }
                    const float bn_l2 = base_n.LengthSquared();
                    base_n = bn_l2 > 1e-8f ? (base_n * (1.0f / sqrtf(bn_l2))) : skull_out;

                    const Vector3 n_left  = (base_n - right * 0.28f) * k_inv_edge_n;
                    const Vector3 n_right = (base_n + right * 0.28f) * k_inv_edge_n;

                    RHI_Vertex_PosTexNorTan& vl = m_vertices[v_base + k * 2 + 0];
                    vl.set_position(pts[k] - right * half_w);
                    vl.set_normal(n_left);
                    vl.set_tangent(tangent);

                    RHI_Vertex_PosTexNorTan& vr = m_vertices[v_base + k * 2 + 1];
                    vr.set_position(pts[k] + right * half_w);
                    vr.set_normal(n_right);
                    vr.set_tangent(tangent);
                }
            }
        }, strand_count);
        SP_PROFILE_CPU_END();

        // Track local ribbon deformation in addition to the rigid head transform.
        SP_PROFILE_CPU_START("strand_hair_upload");
        GeometryBuffer::UpdateVertices(m_vertices.data(), m_global_vertex_offset, static_cast<uint32_t>(m_vertices.size()), true);
        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_END();
    }
}
