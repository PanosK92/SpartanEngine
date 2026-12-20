// Progressive stratification: distinct jittered subcells, with an independently
// scrambled quadtree in every world cell. Existing roots never move when the
// camera's FOV changes the number of candidates we draw from this sequence.
struct GrassSubdivision
{
    uint levels;
    uint seed;
    uint root;
    uint split;
};

GrassSubdivision grass_subdivision(uint capacity, uint seed, float cell_size)
{
    GrassSubdivision grid;
    grid.levels = (uint)ceil(log2((float)max(capacity, 1u)) * 0.5);
    grid.seed = seed;
    grid.root = hash_mix(seed);
    grid.split = 3u; // No tuft clustering. Valid split levels are 0..2.
    if (cell_size <= 0.50f && capacity >= 16u)
        grid.split = cell_size > 0.26f && capacity >= 96u ? 2u : (cell_size > 0.13f ? 1u : 0u);
    return grid;
}

float2 grass_stratified_position(uint index, GrassSubdivision grid, float2 random, inout float vigor)
{
    uint levels = grid.levels;
    uint2 cell = 0u;
    // Each blade batch shares the first scramble. Only the path below
    // that quadrant depends on the blade index.
    if (levels > 0u)
    {
        uint quadrant = (index ^ grid.root) & 3u;
        cell = uint2(quadrant & 1u, quadrant >> 1u);
        uint path = grid.root ^ (quadrant + 0x9e3779b9u);
        [loop] for (uint level = 1u; level < levels; ++level)
        {
            path = hash_mix(path);
            quadrant = ((index >> (2u * level)) ^ path) & 3u;
            cell = cell * 2u + uint2(quadrant & 1u, quadrant >> 1u);
            path ^= quadrant + 0x9e3779b9u;
        }
    }
    float2 jitter = lerp(0.12, 0.88, random);
    float2 position = (float2(cell) + jitter) / (float)(1u << levels);
    // Blades sprout in bunches a few centimetres across. Split the fine
    // cells into multiple crowns so a 34 cm cell never becomes a single
    // giant clump. Keep sparse rings and isolated shoots stratified.
    if (grid.split < 3u)
    {
        uint split = grid.split;
        uint2 crown = cell >> (levels - split);
        uint tuft = hash_mix(grid.seed ^ 0x72416b7du ^ ((crown.x + 4u * crown.y) * 0x1b873593u));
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
