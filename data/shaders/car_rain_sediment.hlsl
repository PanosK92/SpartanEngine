/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// CarDirt stores linear albedo under a square root and coverage in the high
// byte. A moving drop can leave silt in a groove and lift loose grains in the
// same pass. Commit both in one atomic update before crediting the drop.
void rain_exchange_dirt(uint2 cell, inout RainLoad carried, bool sweep, float stamp)
{
    float cut    = float(tex_car_dirt_wear_uav[cell] & 255u) / 255.0f;
    float caught = sweep && cut > 0.1f && carried.mass > 0.01f ? 0.12f * cut : 0.0f;
    float amount = sweep ? carried.mass * caught : stamp;
    float hold   = amount > 0.0f ? min(1.0f, 1.0f - 0.45f * rain_convexity(cell) + 0.8f * cut) : 1.0f;
    float clock  = buffer_frame.car_dirt.x;
    uint color, state;
#if defined(API_WEBGPU)
    // WGSL has no atomics on storage textures.
    color = tex_car_dirt_color_uav[cell];
    state = tex_car_dirt_state_uav[cell];
#else
    InterlockedOr(tex_car_dirt_color_uav[cell], 0u, color);
    // Most swept cells are bare even on a dirty car.
    if ((color >> 24u) == 0u && amount == 0.0f)
    {
        uint wet = uint(min((clock + 60.0f) * 16.0f, 16777215.0f));
        InterlockedMax(tex_car_dirt_state_uav[cell], wet << 8u);
        return;
    }
    InterlockedOr(tex_car_dirt_state_uav[cell], 0u, state);
#endif

    // No waiting on another lane. On contention retry with the coverage
    // that actually survived the other sweep.
    [loop]
    for (uint attempt = 0u; attempt < 4u; ++attempt)
    {
        float covered = float(color >> 24u) / 255.0f;
        float deposit = amount * saturate(1.0f - covered / hold);
        float share   = deposit / max(covered + deposit, 1e-4f);
        float coarse  = dirt_coarse(state);
        float3 rgb    = float3(color & 255u, (color >> 8u) & 255u, (color >> 16u) & 255u) / 255.0f;
        float3 tint   = rgb * rgb;
        if (deposit > 0.0f)
        {
            tint    = lerp(tint, carried.color / carried.mass, share);
            coarse  = lerp(coarse, carried.coarse / carried.mass, share);
            covered = saturate(covered + deposit);
        }

        // Wet slurry moves more readily than a dry crust. A scratch shields
        // the grains in its groove and a loaded drop stops picking them up.
        bool wet    = deposit > 0.0f || float(state >> 8u) / 16.0f > clock;
        float room  = sweep ? saturate(1.0f - carried.mass * (1.0f - caught) / 3.0f) : 0.0f;
        float take  = covered * 0.6f * room * (wet ? 1.4f : 1.0f) * (1.0f - 0.5f * coarse) * (1.0f - 0.6f * cut);
        uint left   = uint((covered - take) * 255.0f + 0.5f);
        uint mixed  = color & 0x00ffffffu;
        if (deposit > 0.0f)
        {
            uint3 q = uint3(sqrt(saturate(tint)) * 255.0f + 0.5f);
            mixed   = q.x | (q.y << 8u) | (q.z << 16u);
        }

        uint updated = mixed | (left << 24u);
#if defined(API_WEBGPU)
        tex_car_dirt_color_uav[cell] = updated;
#else
        uint previous;
        InterlockedCompareExchange(tex_car_dirt_color_uav[cell], color, updated, previous);
        if (previous != color)
        {
            color = previous;
            InterlockedOr(tex_car_dirt_state_uav[cell], 0u, state);
            continue;
        }
#endif

        // Transfer only the mass removed at the texture's actual precision.
        if (sweep)
        {
            take           = max(0.0f, covered - float(left) / 255.0f);
            carried.mass   = carried.mass * (1.0f - caught) + take;
            carried.color  = carried.color * (1.0f - caught) + tint * take;
            carried.coarse = carried.coarse * (1.0f - caught) + coarse * take;
        }

        uint until = uint(min((clock + (deposit > 0.0f ? 150.0f : 60.0f)) * 16.0f, 16777215.0f));
        // A new tide mark is fine silt, irrespective of the source clumps.
        uint grain = dirt_grain(coarse, share > 0.5f ? 0u : dirt_layer(state));
        uint next  = (max(state >> 8u, until) << 8u) | grain;
#if defined(API_WEBGPU)
        tex_car_dirt_state_uav[cell] = next;
#else
        InterlockedCompareExchange(tex_car_dirt_state_uav[cell], state, next, previous);
        if (previous != state)
            InterlockedMax(tex_car_dirt_state_uav[cell], (until << 8u) | (previous & 255u));
#endif
        return;
    }
}

// The sediment of an evaporating bead dries on the local tangent plane.
// Project the footprint back onto the panel, including across atlas seams.
void rain_tide_mark(uint2 cell, uint index, RainLoad carried)
{
    float radius_sq = carried.mass / (0.6f * drop_pi);
    float3 n      = rain_normal(cell);
    float3 t      = normalize(cross(n, abs(n.y) < 0.9f ? float3(0, 1, 0) : float3(1, 0, 0)));
    float3 b      = cross(n, t);
    uint face     = rain_face(n);
    float3 centre = rain_position(face, cell, 0.0f);
    int reach     = radius_sq <= 1.0f ? 0 : min(6, int(ceil(sqrt(radius_sq))));
    float wobble  = hash_unit(hash_mix(index)) * 2.0f * drop_pi;
    [loop]
    for (int y = -reach; y <= reach; ++y)
    {
        [loop]
        for (int x = -reach; x <= reach; ++x)
        {
            uint2 tap    = cell;
            float amount = 0.6f * saturate(radius_sq / 0.36f);
            if (x != 0 || y != 0)
            {
                float r2 = float(x * x + y * y) / radius_sq;
                float jitter = hash_unit(hash_mix(index + uint((y + 6) * 13 + x + 6)));
                float rim = 0.78f + 0.12f * sin(atan2(float(y), float(x)) * 5.0f + wobble) + 0.1f * jitter;
                if (r2 > rim * rim)
                    continue;
                float3 p = centre + (t * float(x) + b * float(y)) * rain_pitch();
                uint target_face = face;
                float3 normal;
                if (!rain_project(target_face, p, tap, normal))
                    continue;
                amount = 0.6f * (1.0f - 0.45f * r2);
            }
            rain_exchange_dirt(tap, carried, false, amount);
        }
    }
}

void rain_wash(uint2 cell, uint index, uint other, uint kind)
{
    if (pass_uint(pass_car_rain::dirty) == 0u)
        return;

    RainLoad carried = rain_loads[index];
    if (kind == 0u)
    {
        rain_exchange_dirt(cell, carried, true, 0.0f);
    }
    else if (kind == 1u)
    {
        RainLoad absorbed = rain_loads[other];
        carried.mass     += absorbed.mass;
        carried.color    += absorbed.color;
        carried.coarse   += absorbed.coarse;
    }
    else
    {
        if (kind == 2u && carried.mass >= 0.02f)
            rain_tide_mark(cell, index, carried);
        carried = (RainLoad)0;
    }
    rain_loads[index] = carried;
}
