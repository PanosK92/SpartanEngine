/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_HASH
#define SPARTAN_COMMON_HASH

// Avalanche all 32 bits before deriving another sample from a spatial hash.
uint hash_mix(uint x)
{
    x = (x ^ (x >> 16u)) * 0x7feb352du;
    x = (x ^ (x >> 15u)) * 0x846ca68bu;
    return x ^ (x >> 16u);
}

uint4 hash_mix(uint4 x)
{
    x = (x ^ (x >> 16u)) * 0x7feb352du;
    x = (x ^ (x >> 15u)) * 0x846ca68bu;
    return x ^ (x >> 16u);
}

float hash_unit(uint bits)
{
    return float(bits) * (1.0f / 4294967296.0f);
}

// The upper 24 bits map exactly to [0, 1) without rounding up to 1.
float hash_unit_high24(uint bits)
{
    return float(bits >> 8u) * (1.0f / 16777216.0f);
}

// PCG RXS-M-XS advances the linear state and permutes a copy for the output.
uint pcg_next(inout uint state)
{
    state     = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint pcg_hash(uint seed)
{
    return pcg_next(seed);
}

float pcg_random(inout uint state)
{
    return hash_unit(pcg_next(state));
}

#endif
