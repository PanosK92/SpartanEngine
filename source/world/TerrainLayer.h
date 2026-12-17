/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ========
#include <array>
#include <cstdint>
#include <string>
//===================

namespace spartan
{
    // hard cap on terrain layers, the shader walks this many rules per pixel before picking the
    // dominant few, every extra slot is a handful of alu so the cap is generous
    const uint32_t terrain_layer_max = 8;

    // must match the terrain_flags bits in shared_buffers.h MaterialParameters
    enum TerrainLayerFlags : uint32_t
    {
        TerrainLayerFlags_None      = 0,
        TerrainLayerFlags_Biplanar  = 1u << 0, // project on the two dominant axes, kills cliff stretching
        TerrainLayerFlags_Pom       = 1u << 1, // parallax occlusion march up close, set at upload from TerrainLayerRule::parallax, never serialized
        TerrainLayerFlags_Snow      = 1u << 2, // driven by the snow accumulation model instead of the generic rule
        TerrainLayerFlags_BelowSea  = 1u << 3, // height range is measured against sea level, not absolute world y
        TerrainLayerFlags_HasMaps   = 1u << 4, // set on the surface material once the analysis maps are baked
        TerrainLayerFlags_Cover     = 1u << 5, // may accumulate on upward-facing prop ledges
        TerrainLayerFlags_Woodland  = 1u << 6, // shared terrain-derived woodland footprint
        TerrainLayerFlags_Open      = 1u << 7, // meadow cover recedes inside woodland
        TerrainLayerFlags_Sand      = 1u << 16, // loose grains, set from TerrainLayerRule::sand, bits 8 to 15 belong to the surface material
        TerrainLayerFlags_Clearing  = 1u << 17, // bare ground between the grass pockets, set from TerrainLayerRule::clearing
        TerrainLayerFlags_Painted   = 1u << 18  // runtime mask in the layer material's second packed slot
    };

    // viewport debug views, packed into bits 12 to 15 of the surface material's terrain_flags
    // must match the terrain_debug_* constants in common_terrain.hlsl
    enum class TerrainDebugView : uint32_t
    {
        Off,
        Weights,
        DominantLayer,
        Curvature,
        Flow,
        Occlusion,
        Insolation,
        Deposition,
        Wear,
        Talus,
        Wetness,
        Max
    };

    // one procedural rule, the shader turns this into a weight per pixel
    // ranges are soft, weight ramps in over the first half of the band and out over the second half
    struct TerrainLayerRule
    {
        // folder under surfaces, textures are albedo/normal/roughness/occlusion/height .png
        std::string name;

        // slope band in degrees from horizontal
        float slope_min = 0.0f;
        float slope_max = 90.0f;

        // altitude band in meters, relative to sea level when TerrainLayerFlags_BelowSea is set
        float height_min = -100000.0f;
        float height_max = 100000.0f;

        // analysis map influences, signed, zero means the layer ignores that channel
        float curvature_influence  = 0.0f; // positive favours concave (gullies), negative favours convex (ridges)
        float flow_influence       = 0.0f; // positive favours water channels
        float occlusion_influence  = 0.0f; // positive favours crevices and valley floors
        float insolation_influence = 0.0f; // positive favours sun facing slopes
        float wear_influence       = 0.0f; // positive favours eroded bedrock
        float deposition_influence = 0.0f; // positive favours accumulated sediment
        float talus_influence      = 0.0f; // positive favours scree below cliffs

        // appearance
        float tiling_scale   = 1.0f; // multiplies the terrain uv
        float blend_contrast = 0.2f; // height blend band width, smaller is sharper
        float porosity       = 0.5f; // wet darkening amount
        float macro_strength = 1.0f; // large scale colour breakup amount
        float weight_bias    = 1.0f; // overall priority against the other layers
        // relief up close, the height map spans this many metres from its darkest to its brightest texel and
        // the parallax march carves exactly that, so a pebble bed is a few centimetres and bedrock a decimetre,
        // 0 skips the march, which is right for a layer whose height map carries no shapes
        float parallax        = 0.0f;
        float normal_strength = 1.0f; // multiplies the normal map slope, above one deepens the grain
        bool surface_cover   = false;
        bool sand            = false; // loose grains: glints, swash wetness, soft ground that takes deep ruts and footprints
        bool clearing        = false; // takes the bare ground the grass pockets leave open, whatever the slope and height bands say

        uint32_t flags = TerrainLayerFlags_None;
        // Linear dry pigment for ejected grains. Negative means use the
        // surface type's default when a layer has no measured albedo.
        std::array<float, 3> particle_tint = {-1.0f, -1.0f, -1.0f};
    };

    // the default rule set, tuned so a terrain with only grass, rock and sand present still reads
    // correctly, and gains dirt, gravel, snow, forest floor and moss the moment those folders exist
    class TerrainLayerDefaults
    {
    public:
        static const std::array<TerrainLayerRule, terrain_layer_max>& Get();
    };

    // scatter layers are the prop half of the same rule system, a slope band, an altitude band and
    // an analysis influence mean exactly what they mean for a surface layer above
    // Separate canopy, regeneration and understory rules can share mesh palettes.
    // This CPU rule count is independent of the eight terrain surface materials.
    const uint32_t terrain_scatter_max = 13;

    enum class TerrainScatterKind : uint32_t
    {
        Mesh,   // instanced entities cloned onto every terrain tile
        Grass,  // gpu procedural grass rings, no entities exist for it
        Detail, // the same gpu rings with a solid mesh, pebbles and chips right around the camera
        Max
    };

    enum TerrainScatterFlags : uint32_t
    {
        TerrainScatterFlags_None           = 0,
        TerrainScatterFlags_Wind           = 1u << 0, // anchored sway on all parts, fine flutter on alpha masked leaves
        TerrainScatterFlags_ColorVariation = 1u << 1, // tint each instance a little differently
        TerrainScatterFlags_Collision      = 1u << 2, // convex hull body on the opaque parts, trunks not leaves
        TerrainScatterFlags_CastShadows    = 1u << 3,
        TerrainScatterFlags_Tumble         = 1u << 4, // fully random rotation, debris that has come to rest
        TerrainScatterFlags_LogSize        = 1u << 5, // sample size logarithmically, wide ranges read better
        TerrainScatterFlags_Canopy         = 1u << 6, // tree canopy contributes to local soundscape coverage
        TerrainScatterFlags_Scrub          = 1u << 7, // shrub coverage, independent of its placement habitat
        TerrainScatterFlags_FollowSurface  = 1u << 8  // bottom-pivot props seated on the rendered terrain detail
    };

    // one prop scatter rule, everything the placer needs to answer where, how many, how big
    struct TerrainScatterLayer
    {
        std::string name;
        // mesh asset, or builtin/grass_blade and builtin/flower for the generated foliage meshes
        std::string mesh_path;
        // Additional interchangeable meshes, separated by semicolons. The shared
        // density budget is partitioned between them, never multiplied.
        std::string mesh_variants;
        uint32_t habitat            = 0; // 0 any, 1 woodland, 2 olive grove, 3 scrub, 4 rock band
        // optional folder under surfaces, when set it replaces the imported materials
        std::string material_folder;
        bool enabled                = false;
        TerrainScatterKind kind     = TerrainScatterKind::Mesh;

        // opt-in bedrock formations; old worlds keep ordinary scatter until enabled
        bool mountain_rocks         = false;
        float formation_spacing     = 300.0f; // metres between possible formation centres
        float formation_length      = 300.0f; // bedrock span along the hillside contour, in metres
        float formation_width       = 130.0f; // bedrock depth across the contour, in metres
        float formation_height      = 90.0f;  // full slab thickness before burial, in metres
        float formation_jitter      = 15.0f;  // degrees of variation within a formation
        float embed_fraction        = 0.45f; // fraction of the mesh thickness below the surface
        float coating               = 0.0f;  // terrain material deposited on upward-facing rock ledges
        float coating_scale         = 3.0f;  // metres per patch, independent of mesh units

        // how many, density is resolution independent so changing the mesh density does not change
        // the prop count, it is the count on ground the rules fully accept
        float density               = 8.0f;  // instances per hectare, or 0 to 1 fill for grass
        uint32_t max_per_tile       = 0;     // 0 is uncapped
        uint32_t seed               = 0;     // change this to reroll the same rules differently

        // where, slope band in degrees from horizontal
        float slope_min             = 0.0f;
        float slope_max             = 35.0f;
        // signed exponent on the position inside the band, positive favours the steep end
        float slope_bias            = 0.0f;

        // where, altitude band in meters above sea level
        float height_min            = 1.0f;
        float height_max            = 100000.0f;
        float height_fade           = 0.0f; // meters of ramp above height_min, keeps shorelines soft

        // where, analysis influences, signed, zero means the layer ignores that channel
        float curvature_influence   = 0.0f; // positive favours concave gullies, negative convex ridges
        float flow_influence        = 0.0f; // positive favours water channels
        float occlusion_influence   = 0.0f; // positive favours crevices and valley floors
        float insolation_influence  = 0.0f; // positive favours sun facing slopes
        float wear_influence        = 0.0f; // positive favours eroded bedrock
        float deposition_influence  = 0.0f; // positive favours accumulated sediment
        float talus_influence       = 0.0f; // positive favours scree below cliffs

        // where, ground type gate, bit i allows surface layer i, 0 allows every layer
        uint32_t ground_mask        = 0;
        // where, biome mask gate, -1 ignores it, 0 grass, 1 trees, 2 rocks
        int mask_channel            = -1;
        float mask_min              = 0.0f;

        // clumping, a radius of zero scatters evenly
        // the gpu kinds read the same three fields as a procedural patch field instead of as placed
        // clusters, radius is the pocket scale, raggedness is the edge fringe, and clump_count is unused
        // because there is nothing to place
        float clump_radius          = 0.0f; // meters
        uint32_t clump_count        = 1;    // instances per clump
        float clump_raggedness      = 1.0f; // 0 is a clean circle, 1 is an organic blob
        // gpu kinds only, fraction of the eligible ground the pockets take, 0 spreads evenly. the ring
        // budget is refilled by the same fraction, so a lower number is denser grass, not less of it
        float clump_coverage        = 0.0f;
        // gpu kinds only, take the ground the pockets left bare instead, for chips and litter that
        // belong between the tufts. only interlocks with a slot sharing the same clump_radius
        bool clump_invert           = false;

        // size, the final scale is mesh_scale times the size pick
        float mesh_scale            = 1.0f; // asset unit fix, the size below is relative to it
        float size_min              = 0.8f;
        float size_max              = 1.2f;
        float size_from_slope       = 0.0f; // 0 to 1, steeper ground picks nearer size_max
        float size_from_altitude    = 0.0f; // 0 to 1, higher ground picks nearer size_max
        float altitude_span         = 180.0f; // meters over which size_from_altitude reaches full
        float giant_chance          = 0.0f; // 0 to 1, odds of a landmark sized instance
        float giant_size            = 0.0f; // size of that landmark, 0 falls back to size_max

        // seating on the surface
        float align_to_normal       = 1.0f;  // 0 stands upright, 1 lies flat on the slope
        float surface_offset        = 0.05f; // meters lifted off the ground, negative pushes it in
        float sink                  = 0.0f;  // fraction of the final size pushed into the ground

        // how the ground creeps over this prop where it meets the terrain, the band itself is derived
        // from the prop's own size at scatter time so a pebble takes a few centimeters where a boulder
        // takes half a meter, this height is a trim on that, 1 leaves it alone
        // sharpness is 0 for a long gradient and 1 for a hard waterline, it is a look rather than a
        // size so it stays authored per layer
        float blend_height          = 1.0f;
        float blend_sharpness       = 0.5f;

        // rendering
        float render_distance       = 0.0f;   // meters, 0 is unlimited
        float shadow_distance       = 150.0f; // meters
        // Optional leaf-only linear texture multiplier. Negative preserves the
        // imported colour; bark and stones are never affected by calibration.
        float foliage_tint[3]       = { -1.0f, -1.0f, -1.0f };
        float foliage_scattering    = 0.35f;

        // gpu kinds only, grass and detail, the three concentric rings the gpu populates around the
        // camera, the spacing is what sets the density and the reach is what sets the cost
        float grass_ring_radius[3]  = { 55.0f, 180.0f, 500.0f };
        float grass_cell_size[3]    = { 0.36f, 0.82f, 2.1f };

        uint32_t flags              = TerrainScatterFlags_CastShadows;

        // runtime only, never serialized, these exist so the editor can show what a rule produced
        // and so one layer can be inspected on its own
        bool solo                   = false;
        uint32_t instance_count     = 0;
        float coverage              = 0.0f; // fraction of the surface this layer accepted
    };

    // the default scatter set, this is the authored forest look, every value here used to be a
    // literal buried in the placement code
    class TerrainScatterDefaults
    {
    public:
        static const std::array<TerrainScatterLayer, terrain_scatter_max>& Get();
    };
}
