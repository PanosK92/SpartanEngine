// Progressive stratification: distinct jittered subcells, with an independently
// scrambled quadtree in every world cell. Existing roots never move when the
// camera's FOV changes the number of candidates we draw from this sequence.
float2 grass_stratified_position(uint index, uint capacity, float2 random, uint seed, float cell_size)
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
    // In the fine cells let some blades share a basal tuft. Keep part of
    // the stratified scatter between tufts and avoid clustering sparse LODs.
    if (cell_size <= 0.32f)
    {
        uint tuft = hash_mix(seed ^ 0x72416b7du);
        float2 root = 0.12f + 0.76f * float2(hash_unit(tuft), hash_unit(hash_mix(tuft)));
        float group = hash_unit(hash_mix(tuft ^ (index * 0x85ebca6bu)));
        position = lerp(position, root, 0.78f * smoothstep(0.22f, 0.63f, group));
    }
    return position;
}
