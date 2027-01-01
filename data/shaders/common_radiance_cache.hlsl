/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RADIANCE_CACHE
#define SPARTAN_COMMON_RADIANCE_CACHE

// world space radiance cache, a spatial hash grid in the spirit of sharc (nvidia 2024), each cell
// holds the cosine weighted radiance arriving over the hemisphere of one normal axis, so a lambert
// surface in it reflects albedo * cell, cells grow with camera distance to keep a steady screen
// density, reflection hits read it for their diffuse bounce and write one bounce ray back into it,
// cells that read other cells converge toward multiple bounces over frames
// a cell also holds the light its surface receives straight from the lights, shadows included, and how much of the
// hemisphere its bounce rays found open to the sky, a reflection lobe wider than the cell cannot resolve more than that,
// so its hits read all of their lighting from the cell and trace nothing
// an entry is 6 uints, key checksum (0 is empty), last bounce frame, bounced rg f16, bounced b f16 | sample count 6 bits |
// sky openness 10 bits, direct rg f16, direct b f16 | last direct frame 16 bits
// the buffer is zeroed at creation, keys are claimed with a compare exchange, the radiance itself is
// written without atomics, a lost race only drops one sample of a moving average

static const uint  radiance_cache_capacity  = 1u << 19;
static const uint  radiance_cache_stride    = 2; // tag and age in the search table
static const uint  radiance_cache_probes    = 8;
static const uint  radiance_cache_max_age   = 1800;  // frames a cell survives without being written (~18s at 100fps)
static const uint  radiance_cache_lit_age   = 32;    // one cycle of direct-light feedback from GI probes
static const uint  radiance_cache_idle_age  = 240;   // frames unwritten before a cell may give its slot to a new one in a full table
static const float radiance_cache_cell_near = 0.25f; // metres, cell size up to 12.5 m from the camera
static const float radiance_cache_window    = 63.0f; // moving average length in samples (6-bit packed max = 63)
static const float radiance_cache_trusted   = 24.0f; // samples before a cell fully replaces the fallback

// Keep the four lighting words of each entry together after the tag table.
// A miss probes four adjacent tag/age pairs without pulling unrelated lighting.
// The allocation, hash, probe order and lifetime are unchanged.
uint radiance_cache_payload(uint base)
{
    return 2u * radiance_cache_capacity + 2u * base;
}

// Cells are fixed in the world. A cabin at speed crosses one every few frames and would keep
// reading cells some other surface filled, so light on surfaces that travel with the camera is
// kept in a second set of cells addressed relative to it. The tag bit keeps the two sets apart.
static float3 radiance_cache_origin = 0.0f;
static uint   radiance_cache_space  = 0u;

void radiance_cache_ride(bool rides)
{
    radiance_cache_origin = rides ? get_camera_position() : float3(0.0f, 0.0f, 0.0f);
    radiance_cache_space  = rides ? (1u << 7u) : 0u;
}

// True when a surface kept its place relative to a travelling camera, given where it was in the previous view.
bool radiance_cache_surface_rides(float3 position, float2 previous_ndc, float previous_z)
{
    precise float3 camera_delta = buffer_frame.camera_position - buffer_frame.camera_position_previous;
    float travel = length(camera_delta);
    if (travel < 0.004f || previous_z <= 0.0f || previous_z >= FLT_MAX_16U)
        return false;

    float2 focal         = max(abs(float2(buffer_frame.projection_previous[0][0], buffer_frame.projection_previous[1][1])), 1e-4f);
    float3 previous_view = float3(previous_ndc * previous_z / focal, previous_z);
    float3 previous      = mul((float3x3)buffer_frame.view_previous, previous_view);
    return length((position - get_camera_position()) - previous) < travel * 0.35f;
}

// The same test for the surface at a g-buffer pixel.
bool radiance_cache_receiver_rides(uint2 pixel, float3 position, float2 screen_uv)
{
    float4 velocity    = tex_velocity[pixel];
    float2 previous_uv = screen_uv - buffer_frame.taa_jitter_current * float2(0.5f, -0.5f) + velocity.xy * float2(-0.5f, 0.5f);
    return radiance_cache_surface_rides(position, uv_to_ndc(previous_uv), abs(velocity.w));
}

// A short ray from such a surface that stays near the camera has hit the same cabin.
bool radiance_cache_hit_rides(bool receiver_rides, float3 position, float hit_distance)
{
    return receiver_rides && hit_distance < 2.0f && length(position - get_camera_position()) < 2.2f;
}

struct RadianceCacheKey
{
    uint slot;
    uint checksum;
};

// Every lookup and update uses the same cell hash. Zero marks an empty slot.
RadianceCacheKey radiance_cache_cell_key(int3 cell, uint tag)
{
    uint3 c = asuint(cell);
    uint h  = pcg_hash(c.x + pcg_hash(c.y + pcg_hash(c.z + pcg_hash(tag))));
    RadianceCacheKey key;
    key.slot     = h & (radiance_cache_capacity - 1u);
    key.checksum = pcg_hash(h ^ 0x9e3779b9u ^ (c.x * 73856093u) ^ (c.y * 19349663u) ^ (c.z * 83492791u)) | 1u;
    return key;
}

// cells double in size with every doubling of the camera distance past 12.5 m
uint radiance_cache_level(float camera_distance)
{
    return (uint)clamp(floor(log2(max(camera_distance * 0.02f / radiance_cache_cell_near, 1.0f))), 0.0f, 15.0f);
}

// edge length in metres of the cell a world position falls in
float radiance_cache_cell_size(float3 position)
{
    return radiance_cache_cell_near * exp2((float)radiance_cache_level(length(position - get_camera_position())));
}

// jitter is a per pixel offset in cell units, it dithers the cell boundaries the denoiser then resolves
// a cell keeps one entry per signed axis (+x -x +y -y +z -z), face picks which, axis * 2 + (negative ? 1 : 0)
RadianceCacheKey radiance_cache_key_face(float3 position, float3 normal, float3 jitter, uint face)
{
    float distance = length(position - get_camera_position());
    uint  level    = radiance_cache_level(distance);
    float size     = radiance_cache_cell_near * exp2((float)level);

    // offset along surface normal and by an irrational cell phase so architectural floors/walls at round world
    // coordinates (e.g. exact 0.25m multiples) never straddle a cell boundary and flicker between adjacent cells
    jitter        -= normal * dot(jitter, normal);
    float3 biased  = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f) + jitter;
    int3 cell      = int3(floor(biased));
    uint tag       = level | (face << 4u) | radiance_cache_space;

    return radiance_cache_cell_key(cell, tag);
}

// the face of the axis the normal leans on the most, samples are written there
RadianceCacheKey radiance_cache_key(float3 position, float3 normal, float3 jitter)
{
    float3 a  = abs(normal);
    uint axis = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint side = normal[axis] < 0.0f ? 1u : 0u;
    return radiance_cache_key_face(position, normal, jitter, axis * 2u + side);
}

// Reject entries from a previous sky or world without clearing the entire hash table.
uint radiance_cache_age_limit()
{
    return min(radiance_cache_max_age, buffer_frame.frame - buffer_frame.radiance_cache_reset_frame);
}

bool radiance_cache_fresh(uint base)
{
    return (buffer_frame.frame - radiance_cache[base + 1u]) <= radiance_cache_age_limit();
}

uint radiance_cache_direct_elapsed(uint blue_stamp)
{
    return (buffer_frame.frame - (blue_stamp >> 16u)) & 0xffffu;
}

float3 radiance_cache_read_direct(uint base, out uint elapsed)
{
    uint rg = radiance_cache[radiance_cache_payload(base) + 2u];
    uint b  = radiance_cache[radiance_cache_payload(base) + 3u];
    elapsed = radiance_cache_direct_elapsed(b);
    return elapsed <= radiance_cache_lit_age ? float3(f16tof32(rg), f16tof32(rg >> 16u), f16tof32(b)) : 0.0f;
}

// Issue the independent checksum reads together. A zero or a stale
// matching entry still terminates the search at its original position.
bool radiance_cache_find(RadianceCacheKey key, out uint base)
{
    base = 0u;
    [loop]
    for (uint i = 0u; i < radiance_cache_probes; i += 4u)
    {
        uint4 offsets = ((key.slot + i + uint4(0u, 1u, 2u, 3u)) & (radiance_cache_capacity - 1u)) * radiance_cache_stride;
        uint4 tags = uint4(radiance_cache[offsets.x], radiance_cache[offsets.y],
                           radiance_cache[offsets.z], radiance_cache[offsets.w]);
        uint4 stops = uint4(tags == 0u) | uint4(tags == key.checksum);
        if (any(stops))
        {
            uint first = stops.x ? 0u : (stops.y ? 1u : (stops.z ? 2u : 3u));
            base = offsets[first];
            if (tags[first] == 0u) return false;
            return radiance_cache_fresh(base);
        }
    }
    return false;
}

// reads one face entry, false when the cell holds nothing fresh for it
bool radiance_cache_read(RadianceCacheKey key, out float3 bounced, out float confidence, out float sky_openness, out float3 direct, out bool direct_valid)
{
    bounced      = 0.0f;
    confidence   = 0.0f;
    sky_openness = 1.0f;
    direct       = 0.0f;
    direct_valid = false;
    uint base;
    if (!radiance_cache_find(key, base))
        return false;
    uint rg      = radiance_cache[radiance_cache_payload(base) + 0u];
    uint bn      = radiance_cache[radiance_cache_payload(base) + 1u];
    confidence   = saturate(float((bn >> 16u) & 63u) / radiance_cache_trusted);
    sky_openness = float(bn >> 22u) / 1023.0f;
    uint elapsed;
    direct       = radiance_cache_read_direct(base, elapsed);
    direct_valid = elapsed <= radiance_cache_lit_age;
    bounced      = float3(f16tof32(rg), f16tof32(rg >> 16u), f16tof32(bn));
    return true;
}

// reads bounced radiance and confidence only, skipping direct lighting words when callers only need diffuse bounce
bool radiance_cache_read_bounced(RadianceCacheKey key, out float3 bounced, out float confidence)
{
    bounced    = 0.0f;
    confidence = 0.0f;
    uint base;
    if (!radiance_cache_find(key, base))
        return false;
    uint rg    = radiance_cache[radiance_cache_payload(base) + 0u];
    uint bn    = radiance_cache[radiance_cache_payload(base) + 1u];
    confidence = saturate(float((bn >> 16u) & 63u) / radiance_cache_trusted);
    bounced    = float3(f16tof32(rg), f16tof32(rg >> 16u), f16tof32(bn));
    return true;
}

// c1-continuous 2x2 hermite-interpolated bounced-only lookup (4 probes instead of 9, skips direct words)
float3 radiance_cache_lookup_bounced_smooth(float3 position, float3 normal, out float confidence)
{
    float  distance = length(position - get_camera_position());
    uint   level    = radiance_cache_level(distance);
    float  size     = radiance_cache_cell_near * exp2((float)level);

    float3 a    = abs(normal);
    uint   axis = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint   face = axis * 2u + (normal[axis] < 0.0f ? 1u : 0u);
    uint   ax_u = (axis == 0u) ? 1u : 0u;
    uint   ax_v = (axis == 2u) ? 1u : 2u;

    float3 biased  = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f);
    float2 f_uv    = float2(biased[ax_u], biased[ax_v]) - 0.5f;
    int2   base_uv = int2(floor(f_uv));
    float2 frac_uv = saturate(f_uv - float2(base_uv));
    frac_uv        = frac_uv * frac_uv * (3.0f - 2.0f * frac_uv);
    int    base_n  = int(floor(biased[axis]));
    uint   tag     = level | (face << 4u) | radiance_cache_space;

    float3 bounced_sum = 0.0f;
    float  conf_sum    = 0.0f;
    float  w_sum       = 0.0f;

    [unroll]
    for (int dv = 0; dv <= 1; dv++)
    {
        float wy = dv == 0 ? (1.0f - frac_uv.y) : frac_uv.y;
        [unroll]
        for (int du = 0; du <= 1; du++)
        {
            float w_bi = (du == 0 ? (1.0f - frac_uv.x) : frac_uv.x) * wy;
            int3  cell;
            cell[axis] = base_n;
            cell[ax_u] = base_uv.x + du;
            cell[ax_v] = base_uv.y + dv;

            RadianceCacheKey key = radiance_cache_cell_key(cell, tag);

            float3 b_tap;
            float  c_tap;
            if (radiance_cache_read_bounced(key, b_tap, c_tap) && c_tap > 0.0f)
            {
                float w      = w_bi * max(c_tap, 0.1f);
                bounced_sum += b_tap * w;
                conf_sum    += c_tap * w_bi;
                w_sum       += w;
            }
        }
    }

    if (w_sum > 1e-4f)
    {
        confidence = saturate(conf_sum);
        return bounced_sum * rcp(w_sum);
    }

    confidence = 0.0f;
    return 0.0f;
}

// Bounced light averaged over the same surface up to 2.5 cells around the position. A cell gathers one bounce ray at a
// time, so neighbours settle on different tints, a pattern on every wall when no denoiser follows. Bounced light barely
// changes over that distance. The weight reaches zero at the rim, so no cell pops in or out as the position moves.
float3 radiance_cache_lookup_bounced_wide(float3 position, float3 normal, float3 fallback)
{
    uint  level = radiance_cache_level(length(position - get_camera_position()));
    float size  = radiance_cache_cell_near * exp2((float)level);

    float3 a    = abs(normal);
    uint   axis = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint   tag  = level | ((axis * 2u + (normal[axis] < 0.0f ? 1u : 0u)) << 4u) | radiance_cache_space;

    float3 biased = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f);
    int3   center = int3(floor(biased));
    float3 f      = biased - float3(center) - 0.5f;
    float2 f_uv   = axis == 0u ? f.yz : (axis == 1u ? f.xz : f.xy);
    int3   step_u = axis == 0u ? int3(0, 1, 0) : int3(1, 0, 0);
    int3   step_v = axis == 2u ? int3(0, 1, 0) : int3(0, 0, 1);

    float3 bounced_sum = 0.0f;
    float  w_sum       = 0.0f;
    [loop]
    for (int dv = -2; dv <= 2; dv++)
    {
        [loop]
        for (int du = -2; du <= 2; du++)
        {
            float2 offset = float2(du, dv) - f_uv;
            float  w      = saturate(1.0f - dot(offset, offset) / 6.25f);
            w            *= w;
            if (w < 1e-3f)
                continue;

            float3 b_tap;
            float  c_tap;
            if (radiance_cache_read_bounced(radiance_cache_cell_key(center + du * step_u + dv * step_v, tag), b_tap, c_tap) && c_tap > 0.0f)
            {
                w           *= max(c_tap, 0.1f);
                bounced_sum += b_tap * w;
                w_sum       += w;
            }
        }
    }
    return w_sum > 1e-4f ? bounced_sum / w_sum : fallback;
}

float3 radiance_cache_compress(float3 color, float knee, float shoulder)
{
    float luma = luminance(color);
    if (luma <= knee)
        return max(color, 0.0f);

    float excess     = luma - knee;
    float compressed = knee + excess / (1.0f + excess / max(shoulder, 1e-3f));
    return max(color, 0.0f) * (compressed / max(luma, 1e-6f));
}

// A single ray hitting a tiny LED can be thousands of times brighter than
// the adapted scene. Limit its first contribution in exposure-relative units
// and let repeated hits on an extended emitter converge to full brightness.
float3 radiance_limit_emitter(float3 sample_rad, float3 previous)
{
    float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
    float limit       = luminance(previous) * 6.0f + paper_white * 2.0f;
    return radiance_cache_compress(sample_rad, min(12.0f, limit), min(8.0f, limit));
}

// returns the bounced light, direct is what the lights deliver, both as the radiance a lambert surface multiplies its albedo with
// confidence ramps from 0 for an empty cell to 1 once it holds radiance_cache_trusted samples
// the face is picked from the jittered normal so the seam between faces dithers and the denoiser blends it
static const float radiance_cache_face_band = 0.3f;
float3 radiance_cache_lookup(float3 position, float3 normal, float3 jitter, out float confidence, out float sky_openness, out float3 direct)
{
    float3 nudged = normal + jitter * (2.0f * radiance_cache_face_band);
    float3 a      = abs(nudged);
    uint   axis   = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint   face   = axis * 2u + (normal[axis] < 0.0f ? 1u : 0u);

    float3 bounced;
    bool   direct_valid;
    radiance_cache_read(radiance_cache_key_face(position, normal, jitter, face), bounced, confidence, sky_openness, direct, direct_valid);
    return bounced;
}

// smooth 2x2 bilinear tangent-plane filter across neighboring world radiance cache cells so 0.25m cell edges never tile on floors/walls
float3 radiance_cache_lookup_filtered(float3 position, float3 normal, float3 jitter, out float confidence, out float sky_openness, out float3 direct, out float direct_confidence)
{
    float  distance = length(position - get_camera_position());
    uint   level    = radiance_cache_level(distance);
    float  size     = radiance_cache_cell_near * exp2((float)level);

    float3 a    = abs(normal);
    uint   axis = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint   face = axis * 2u + (normal[axis] < 0.0f ? 1u : 0u);
    uint   ax_u = (axis == 0u) ? 1u : 0u;
    uint   ax_v = (axis == 2u) ? 1u : 2u;

    jitter       -= normal * dot(jitter, normal);
    float3 biased = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f) + jitter;
    float2 f_uv   = float2(biased[ax_u], biased[ax_v]) - 0.5f;
    int2   base_uv = int2(floor(f_uv));
    float2 frac_uv = saturate(f_uv - float2(base_uv));
    int    base_n  = int(floor(biased[axis]));
    uint   tag     = level | (face << 4u) | radiance_cache_space;

    float3 bounced_sum = 0.0f;
    float3 direct_sum  = 0.0f;
    float  conf_sum    = 0.0f;
    float  open_sum    = 0.0f;
    float  w_sum       = 0.0f;
    float  w_all       = 0.0f;
    float  direct_w    = 0.0f;
    direct_confidence  = 0.0f;

    // Advance along the two tangent axes without dynamic vector writes.
    int3 origin = axis == 0u ? int3(base_n, base_uv) : axis == 1u ? int3(base_uv.x, base_n, base_uv.y) : int3(base_uv, base_n);
    int3 step_u = axis == 0u ? int3(0, 1, 0) : int3(1, 0, 0);
    int3 step_v = axis == 2u ? int3(0, 1, 0) : int3(0, 0, 1);
    [unroll]
    for (int dv = 0; dv <= 1; dv++)
    {
        [unroll]
        for (int du = 0; du <= 1; du++)
        {
            float w_bi = (du == 0 ? (1.0f - frac_uv.x) : frac_uv.x) * (dv == 0 ? (1.0f - frac_uv.y) : frac_uv.y);
            int3 cell = origin + du * step_u + dv * step_v;
            RadianceCacheKey key = radiance_cache_cell_key(cell, tag);

            float3 b_tap, d_tap;
            float  c_tap, o_tap;
            bool   direct_valid;
            if (radiance_cache_read(key, b_tap, c_tap, o_tap, d_tap, direct_valid) && c_tap > 0.0f)
            {
                float w = w_bi * max(c_tap, 0.1f);
                bounced_sum += b_tap * w;
                open_sum    += o_tap * w;
                conf_sum    += c_tap * w_bi;
                w_sum       += w;
                // A fresh shadow contributes black. A missing light sample
                // lowers confidence without darkening neighboring samples.
                if (direct_valid)
                {
                    direct_sum        += d_tap * w;
                    direct_w          += w;
                    direct_confidence += c_tap * w_bi;
                }
            }
            w_all += w_bi;
        }
    }

    if (w_sum > 1e-4f)
    {
        float inv_w       = rcp(w_sum);
        confidence        = saturate(conf_sum / max(w_all, 1e-4f));
        sky_openness      = open_sum * inv_w;
        direct            = direct_sum / max(direct_w, 1e-4f);
        direct_confidence = saturate(direct_confidence / max(w_all, 1e-4f));
        return bounced_sum * inv_w;
    }

    confidence        = 0.0f;
    sky_openness      = 1.0f;
    direct            = 0.0f;
    direct_confidence = 0.0f;
    return 0.0f;
}

float3 radiance_cache_lookup_filtered(float3 position, float3 normal, float3 jitter, out float confidence, out float sky_openness, out float3 direct)
{
    float direct_confidence;
    return radiance_cache_lookup_filtered(position, normal, jitter, confidence, sky_openness, direct, direct_confidence);
}

// continuous in both position and normal, for curved surfaces smaller than a cell. The faces blend by the squared
// normal like an ambient cube, picking one draws a hard edge wherever a finger turns past 45 degrees, and the
// cells blend along all three axes
float3 radiance_cache_lookup_volume(float3 position, float3 normal, out float confidence, out float sky_openness, out float3 direct, out float direct_confidence)
{
    uint   level  = radiance_cache_level(length(position - get_camera_position()));
    float  size   = radiance_cache_cell_near * exp2((float)level);
    float3 coord  = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f) - 0.5f;
    int3   origin = int3(floor(coord));
    float3 f      = coord - float3(origin);
    float3 faces  = normal * normal;

    float3 bounced_sum = 0.0f;
    float3 direct_sum  = 0.0f;
    float  open_sum    = 0.0f;
    float  conf_sum    = 0.0f;
    float  direct_conf = 0.0f;
    float  w_sum       = 0.0f;
    float  direct_w    = 0.0f;

    [loop]
    for (uint axis = 0u; axis < 3u; axis++)
    {
        // flat trim leans on one axis and pays for one face
        if (faces[axis] < 0.02f)
            continue;

        uint tag = level | ((axis * 2u + (normal[axis] < 0.0f ? 1u : 0u)) << 4u) | radiance_cache_space;
        [loop]
        for (uint i = 0u; i < 8u; i++)
        {
            uint3  corner = uint3(i & 1u, (i >> 1u) & 1u, i >> 2u);
            float3 t      = lerp(1.0f - f, f, float3(corner));
            float  w_tri  = t.x * t.y * t.z * faces[axis];
            if (w_tri < 1e-3f)
                continue;

            float3 b_tap, d_tap;
            float  c_tap, o_tap;
            bool   direct_valid;
            if (radiance_cache_read(radiance_cache_cell_key(origin + int3(corner), tag), b_tap, c_tap, o_tap, d_tap, direct_valid) && c_tap > 0.0f)
            {
                float w      = w_tri * max(c_tap, 0.1f);
                bounced_sum += b_tap * w;
                open_sum    += o_tap * w;
                conf_sum    += c_tap * w_tri;
                w_sum       += w;
                if (direct_valid)
                {
                    direct_sum  += d_tap * w;
                    direct_w    += w;
                    direct_conf += c_tap * w_tri;
                }
            }
        }
    }

    // a surface only passes through about half of the cells around it, the empty ones say nothing about the rest
    confidence        = saturate(conf_sum * 2.0f);
    direct_confidence = saturate(direct_conf * 2.0f);
    sky_openness      = w_sum > 1e-5f ? open_sum / w_sum : 1.0f;
    direct            = direct_w > 1e-5f ? direct_sum / direct_w : 0.0f;
    return w_sum > 1e-5f ? bounced_sum / w_sum : 0.0f;
}

// c1-continuous 3x3 quadratic b-spline tangent-plane filter for primary screen rough-specular fallbacks so 0.25m cache cells
// blend without any visible diamond/square pillow boundaries even on matte floors or walls
float3 radiance_cache_lookup_smooth(float3 position, float3 normal, float3 jitter, out float confidence, out float sky_openness, out float3 direct)
{
    float  distance = length(position - get_camera_position());
    uint   level    = radiance_cache_level(distance);
    float  size     = radiance_cache_cell_near * exp2((float)level);

    float3 a    = abs(normal);
    uint   axis = a.x > a.y && a.x > a.z ? 0u : (a.y > a.z ? 1u : 2u);
    uint   face = axis * 2u + (normal[axis] < 0.0f ? 1u : 0u);
    uint   ax_u = (axis == 0u) ? 1u : 0u;
    uint   ax_v = (axis == 2u) ? 1u : 2u;

    jitter        -= normal * dot(jitter, normal);
    float3 biased  = (position - radiance_cache_origin) / size + normal * 0.12f + float3(0.137f, 0.293f, 0.419f) + jitter;
    float2 coord   = float2(biased[ax_u], biased[ax_v]);
    int2   base_uv = int2(floor(coord));
    float2 f       = (coord - float2(base_uv)) - 0.5f;
    int    base_n  = int(floor(biased[axis]));
    uint   tag     = level | (face << 4u) | radiance_cache_space;

    float3 wu = float3(0.5f * (0.5f - f.x) * (0.5f - f.x), 0.75f - f.x * f.x, 0.5f * (0.5f + f.x) * (0.5f + f.x));
    float3 wv = float3(0.5f * (0.5f - f.y) * (0.5f - f.y), 0.75f - f.y * f.y, 0.5f * (0.5f + f.y) * (0.5f + f.y));

    float3 bounced_sum = 0.0f;
    float3 direct_sum  = 0.0f;
    float  conf_sum    = 0.0f;
    float  open_sum    = 0.0f;
    float  w_sum       = 0.0f;
    float  w_all       = 0.0f;
    float  direct_w    = 0.0f;

    [unroll]
    for (int dv = -1; dv <= 1; dv++)
    {
        float wy = wv[dv + 1];
        [unroll]
        for (int du = -1; du <= 1; du++)
        {
            float w_sp = wu[du + 1] * wy;
            int3  cell;
            cell[axis] = base_n;
            cell[ax_u] = base_uv.x + du;
            cell[ax_v] = base_uv.y + dv;

            RadianceCacheKey key = radiance_cache_cell_key(cell, tag);

            float3 b_tap, d_tap;
            float  c_tap, o_tap;
            bool   direct_valid;
            if (radiance_cache_read(key, b_tap, c_tap, o_tap, d_tap, direct_valid) && c_tap > 0.0f)
            {
                float w = w_sp * max(c_tap, 0.1f);
                bounced_sum += b_tap * w;
                direct_sum  += d_tap * w;
                direct_w    += direct_valid ? w : 0.0f;
                open_sum    += o_tap * w;
                conf_sum    += c_tap * w_sp;
                w_sum       += w;
            }
            w_all += w_sp;
        }
    }

    if (w_sum > 1e-4f)
    {
        float inv_w  = rcp(w_sum);
        confidence   = saturate(conf_sum / max(w_all, 1e-4f));
        sky_openness = open_sum * inv_w;
        direct       = direct_sum / max(direct_w, 1e-4f);
        return bounced_sum * inv_w;
    }

    confidence   = 0.0f;
    sky_openness = 1.0f;
    direct       = 0.0f;
    return 0.0f;
}

// A sunlit patch is a valid diffuse sample even if the previous ray hit shade.
// Bound the protected energy by the unoccluded Lambert response at this normal.
float3 radiance_cache_sun_diffuse(float3 normal)
{
    if (buffer_frame.cluster_light_count == 0u || (light_parameters[0].flags & 1u) == 0u)
        return 0.0f;

    return get_sun_radiance() * (INV_PI * saturate(dot(normal, -light_parameters[0].direction)));
}

// Direct light changes as headlights pass. A sparse refresh should replace
// more of the old sample than multiple measurements in the same frame.
void radiance_cache_write_direct(uint base, float3 direct, float count, float3 normal)
{
    float sun = luminance(radiance_cache_sun_diffuse(normal));
    direct = radiance_cache_compress(max(direct, 0.0f), max(8.0f, sun), 16.0f);
    if (count > 0.0f)
    {
        uint elapsed;
        float3 lit = radiance_cache_read_direct(base, elapsed);
        if (elapsed <= radiance_cache_lit_age)
        {
            if (count >= 2.0f)
            {
                float limit = max(luminance(lit) * 1.8f + 0.15f, max(0.50f, sun));
                float dl    = luminance(direct);
                direct     *= dl > limit ? limit / dl : 1.0f;
            }
            float weight = max(rcp(count + 1.0f), float(elapsed) / float(radiance_cache_lit_age));
            weight       = max(weight, radiance_cache_space != 0u ? 0.125f : 0.0f);
            direct       = lerp(lit, direct, weight);
        }
    }
    direct = min(direct, FLT_MAX_16U);
    radiance_cache[radiance_cache_payload(base) + 2u] = f32tof16(direct.r) | (f32tof16(direct.g) << 16u);
    radiance_cache[radiance_cache_payload(base) + 3u] = f32tof16(direct.b) | (buffer_frame.frame << 16u);
}

// updates only direct light in an existing fresh cell, preserving clean probe-filtered bounced irradiance
void radiance_cache_update_direct(float3 position, float3 normal, float3 jitter, float3 direct)
{
    if (any(isnan(direct)) || any(isinf(direct)))
        return;

    RadianceCacheKey key = radiance_cache_key(position, normal, jitter);
    [loop]
    for (uint i = 0; i < radiance_cache_probes; i++)
    {
        uint base   = ((key.slot + i) & (radiance_cache_capacity - 1u)) * radiance_cache_stride;
        uint stored = radiance_cache[base];
        if (stored == 0u)
            return;
        if (stored == key.checksum && radiance_cache_fresh(base))
        {
            float count = float((radiance_cache[radiance_cache_payload(base) + 1u] >> 16u) & 63u);
            radiance_cache_write_direct(base, direct, count, normal);
            return;
        }
    }
}

// folds one sample into the entry at base, an entry that was just claimed starts from nothing
void radiance_cache_write(uint base, bool claimed, float3 radiance, float sky_openness, float3 direct, bool emissive,
    bool bounce_only, float3 normal, float bounce_sun_luma)
{
    float  count = 0.0f;
    float3 value = 0.0f;
    float  open  = 0.0f;
    uint   age   = buffer_frame.frame - radiance_cache[base + 1u];
    if (!claimed && age <= radiance_cache_age_limit())
    {
        uint rg = radiance_cache[radiance_cache_payload(base) + 0u];
        uint bn = radiance_cache[radiance_cache_payload(base) + 1u];
        value   = float3(f16tof32(rg), f16tof32(rg >> 16u), f16tof32(bn));
        count   = float((bn >> 16u) & 63u);
        open    = float(bn >> 22u) / 1023.0f;
    }

    if (!bounce_only)
    {
        radiance_cache_write_direct(base, direct, count, normal);
    }
    else if (count == 0.0f || radiance_cache_direct_elapsed(radiance_cache[radiance_cache_payload(base) + 3u]) > radiance_cache_lit_age)
    {
        // Frame zero can be fresh at startup or on a 16-bit wrap. Keep
        // uninitialized direct samples just outside the valid window.
        radiance_cache[radiance_cache_payload(base) + 2u] = 0u;
        radiance_cache[radiance_cache_payload(base) + 3u] = (buffer_frame.frame - radiance_cache_lit_age - 1u) << 16u;
    }

    // The bounce is already reflected at the far hit, so its daylight bound
    // includes that surface's albedo. Sky and emitter samples keep their own limits.
    radiance = max(radiance, 0.0f);
    radiance = emissive ? radiance_limit_emitter(radiance, value) : radiance_cache_compress(radiance, max(4.0f, bounce_sun_luma), 8.0f);

    // start running outlier suppression early (count >= 2) so sparse 1-spp fireflies never bake into 0.25m ceiling/floor cells
    if (count >= 2.0f)
    {
        float value_luminance = luminance(value);
        float limit           = max(value_luminance * 1.8f + 0.15f, max(1.0f, bounce_sun_luma));
        float l               = luminance(radiance);
        if (!emissive && l > limit)
            radiance *= limit / l;
    }

    // A cabin drives through changing light, its cells may not remember more than half a second of it.
    float min_weight = radiance_cache_space != 0u ? 1.0f / 24.0f : (bounce_only ? 1.0f / 128.0f : 1.0f / 256.0f);
    count            = min(count + 1.0f, radiance_cache_window);
    float weight     = count >= radiance_cache_window ? min_weight : max(1.0f / count, min_weight);
    // A wall seen only by occasional secondary rays can otherwise retain a
    // passing light for minutes. Age the history in frames as well as samples.
    // Filtered screen probes are less noisy than individual bounce rays.
    // One bounce ray may not replace a tenth of a populated cell, or neighbouring cells drift apart.
    weight = max(weight, bounce_only ? saturate(float(age) / 32.0f) : min(float(age) / 96.0f, 0.08f));
    value            = min(lerp(value, radiance, weight), FLT_MAX_16U);
    open             = saturate(lerp(open, sky_openness, weight));

    radiance_cache[radiance_cache_payload(base) + 0u] = f32tof16(value.r) | (f32tof16(value.g) << 16u);
    radiance_cache[radiance_cache_payload(base) + 1u] = f32tof16(value.b) | (uint(count) << 16u) | (uint(open * 1023.0f + 0.5f) << 22u);
    radiance_cache[base + 1u] = buffer_frame.frame;
}

// sky_openness is 1 when the bounce ray that gathered the radiance left the scene, 0 when it hit something
void radiance_cache_update(float3 position, float3 normal, float3 jitter, float3 radiance, float sky_openness, float3 direct, bool emissive = false,
    float bounce_sun_luma = 0.0f, bool bounce_only = false)
{
    // Keep tracing the current scene while the sky panorama converges, but
    // don't feed transitional lighting back into the long-lived cache.
    if (buffer_frame.frame - buffer_frame.radiance_cache_reset_frame < 8u)
        return;

    if (any(isnan(radiance)) || any(isinf(radiance)) || any(isnan(direct)) || any(isinf(direct)))
        return;

    RadianceCacheKey key = radiance_cache_key(position, normal, jitter);
    uint frame           = buffer_frame.frame;
    uint idle_base       = 0u;
    uint idle_key        = 0u;
    uint idle_age        = radiance_cache_idle_age;
    [loop]
    for (uint i = 0; i < radiance_cache_probes; i++)
    {
        uint base = ((key.slot + i) & (radiance_cache_capacity - 1u)) * radiance_cache_stride;
        uint previous;
        InterlockedCompareExchange(radiance_cache[base], 0u, key.checksum, previous);
        bool claimed = previous == 0u;
        if (!claimed && previous != key.checksum)
        {
            // a cell nobody wrote for a while is evicted, the camera left it behind, among the ones still
            // alive the one left alone the longest is remembered
            uint age = frame - radiance_cache[base + 1u];
            if (age <= radiance_cache_age_limit())
            {
                if (age > idle_age)
                {
                    idle_age  = age;
                    idle_base = base;
                    idle_key  = previous;
                }
                continue;
            }
            uint evicted;
            InterlockedCompareExchange(radiance_cache[base], previous, key.checksum, evicted);
            if (evicted != previous)
                continue;
            claimed = true;
        }

        radiance_cache_write(base, claimed, radiance, sky_openness, direct, emissive, bounce_only, normal, bounce_sun_luma);
        return;
    }

    // every probe holds a live cell, the camera moved on faster than cells age out, what is in view is written
    // every few frames, so the cell that has gone unwritten the longest makes room and a new view does not
    // wait on the one before it
    if (idle_key != 0u)
    {
        uint evicted;
        InterlockedCompareExchange(radiance_cache[idle_base], idle_key, key.checksum, evicted);
        if (evicted == idle_key)
        {
            radiance_cache_write(idle_base, true, radiance, sky_openness, direct, emissive, bounce_only, normal, bounce_sun_luma);
        }
    }
}

// updates bounced radiance and sky openness from a screen probe without overwriting existing direct light,
// claiming an empty or expired cell so matte surfaces untouched by reflections also populate the cache
void radiance_cache_update_bounced(float3 position, float3 normal, float3 jitter, float3 radiance, float sky_openness)
{
    radiance_cache_update(position, normal, jitter, radiance, sky_openness, 0.0f, false, 0.0f, true);
}

#endif
