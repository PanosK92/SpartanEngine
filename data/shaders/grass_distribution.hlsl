// Progressive stratification: distinct jittered subcells, with an independently
// scrambled quadtree in every world cell. Existing roots never move when the
// camera's FOV changes the number of candidates we draw from this sequence.
float2 grass_stratified_position(uint index, uint capacity, float2 random, uint seed, float cell_size, inout float vigor)
{
    uint levels = (uint)ceil(log2((float)max(capacity, 1u)) * 0.5);
    uint2 cell = 0u;
    uint path = seed;
    [loop] for (uint level = 0; level < levels; ++level)
    {
        path = hash_mix(path);
        uint quadrant = ((index >> (2u * level)) & 3u) ^ (path & 3u);
        cell = cell * 2u + uint2(quadrant & 1u, quadrant >> 1u);
        path ^= quadrant + 0x9e3779b9u;
    }
    float2 jitter = lerp(0.12, 0.88, random);
    float2 position = (float2(cell) + jitter) / (float)(1u << levels);
    // Blades sprout in bunches a few centimetres across. Split the fine
    // cells into multiple crowns so a 34 cm cell never becomes a single
    // giant clump. Keep sparse rings and isolated shoots stratified.
    if (cell_size <= 0.50f && capacity >= 16u)
    {
        uint split = cell_size > 0.26f && capacity >= 96u ? 2u : (cell_size > 0.13f ? 1u : 0u);
        uint2 crown = cell >> (levels - split);
        uint tuft = hash_mix(seed ^ 0x72416b7du ^ ((crown.x + 4u * crown.y) * 0x1b873593u));
        float2 center = 0.12f + 0.76f * float2(tuft & 255u, (tuft >> 8u) & 255u) / 255.0f;
        float2 root = (float2(crown) + center) / float(1u << split);
        float group = hash_unit(hash_mix(tuft ^ (index * 0x85ebca6bu)));
        // Leave roughly 18 mm of spread in an 85 mm pocket so neighbouring
        // roots stay distinct even several kilometres from the origin.
        float gather = 0.79f * smoothstep(0.18f, 0.67f, group);
        position = lerp(position, root, gather);

        // Neighbours share a growth bias. Use independent bits of the
        // crown seed so tall tufts aren't always on the same side.
        float bias = float(tuft >> 16u) / 65535.0f - 0.5f;
        vigor = saturate(vigor + 0.65f * gather * bias);
    }
    return position;
}
