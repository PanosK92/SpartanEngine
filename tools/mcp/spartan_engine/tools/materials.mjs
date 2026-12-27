/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { textured_material_scalar_keys, textured_material_scalars } from "../building_blocks.mjs";
import { send_engine_command } from "../core/engine_session.mjs";
import { edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";
import { material_file_name } from "../world_resources.mjs";
import { safe_asset_name, vector4 } from "./shapes.mjs";

const material_texture_type = z.enum(["color", "albedo", "base_color", "roughness", "metalness", "metallic", "normal", "occlusion", "ao", "emission", "emissive", "height", "alpha_mask", "alpha", "packed"]);

function srgb_to_linear(color)
{
  return color.map((value, index) =>
  {
    if (index === 3)
    {
      return value;
    }
    return value <= 0.04045
      ? value / 12.92
      : ((value + 0.055) / 1.055) ** 2.4;
  });
}

const semantic_material = z.enum([
  "painted_wall",
  "paint",
  "wood",
  "black_plastic",
  "fabric",
  "metal",
  "chrome",
  "glass",
  "screen",
  "screen_on",
  "emissive",
  "concrete",
  "asphalt",
  "masonry",
  "rubber",
  "road_paint",
  "painted_metal",
]);

const palette_themes = {
  cozy: {
    painted_wall: [0.58, 0.68, 0.48, 1],
    paint: [0.72, 0.48, 0.3, 1],
    wood: [0.46, 0.24, 0.1, 1],
    fabric: [0.72, 0.56, 0.42, 1],
    metal: [0.58, 0.54, 0.48, 1],
    screen: [0.015, 0.02, 0.028, 1],
    screen_on: [0.16, 0.48, 0.92, 1],
    emissive: [1, 0.72, 0.38, 1],
  },
  neutral: {
    painted_wall: [0.72, 0.72, 0.68, 1],
    paint: [0.5, 0.52, 0.55, 1],
    wood: [0.38, 0.24, 0.14, 1],
    fabric: [0.52, 0.54, 0.58, 1],
    metal: [0.62, 0.64, 0.68, 1],
    screen: [0.012, 0.016, 0.022, 1],
    screen_on: [0.2, 0.55, 0.95, 1],
    emissive: [0.9, 0.92, 1, 1],
  },
  cool: {
    painted_wall: [0.42, 0.58, 0.72, 1],
    paint: [0.24, 0.42, 0.72, 1],
    wood: [0.32, 0.25, 0.2, 1],
    fabric: [0.38, 0.5, 0.68, 1],
    metal: [0.56, 0.64, 0.72, 1],
    screen: [0.008, 0.014, 0.026, 1],
    screen_on: [0.08, 0.62, 1, 1],
    emissive: [0.55, 0.78, 1, 1],
  },
  vibrant: {
    painted_wall: [0.38, 0.7, 0.48, 1],
    paint: [0.9, 0.22, 0.16, 1],
    wood: [0.5, 0.2, 0.06, 1],
    fabric: [0.72, 0.28, 0.68, 1],
    metal: [0.7, 0.72, 0.76, 1],
    screen: [0.01, 0.012, 0.022, 1],
    screen_on: [0.12, 0.8, 1, 1],
    emissive: [1, 0.35, 0.08, 1],
  },
  industrial: {
    painted_wall: [0.48, 0.5, 0.48, 1],
    paint: [0.82, 0.48, 0.08, 1],
    wood: [0.28, 0.18, 0.1, 1],
    fabric: [0.26, 0.3, 0.32, 1],
    metal: [0.48, 0.52, 0.56, 1],
    screen: [0.008, 0.012, 0.016, 1],
    screen_on: [0.12, 0.68, 0.9, 1],
    emissive: [1, 0.58, 0.18, 1],
  },
  retail: {
    painted_wall: [0.78, 0.76, 0.7, 1],
    paint: [0.12, 0.48, 0.72, 1],
    wood: [0.52, 0.32, 0.16, 1],
    fabric: [0.62, 0.56, 0.48, 1],
    metal: [0.66, 0.68, 0.7, 1],
    screen: [0.012, 0.016, 0.022, 1],
    screen_on: [0.16, 0.72, 1, 1],
    emissive: [0.96, 0.78, 0.42, 1],
  },
  aviation: {
    painted_wall: [0.62, 0.66, 0.68, 1],
    paint: [0.1, 0.32, 0.58, 1],
    wood: [0.32, 0.24, 0.18, 1],
    fabric: [0.28, 0.36, 0.44, 1],
    metal: [0.58, 0.64, 0.7, 1],
    screen: [0.006, 0.014, 0.022, 1],
    screen_on: [0.08, 0.7, 1, 1],
    emissive: [0.9, 0.76, 0.34, 1],
  },
};

const semantic_finish_rules = {
  painted_wall: {
    roughness: 0.78,
    metalness: 0,
  },
  paint: {
    roughness: 0.42,
    metalness: 0.05,
    clearcoat: 0.18,
  },
  wood: {
    roughness: 0.62,
    metalness: 0,
  },
  black_plastic: {
    roughness: 0.48,
    metalness: 0,
  },
  fabric: {
    roughness: 0.9,
    metalness: 0,
    sheen: 0.25,
  },
  metal: {
    roughness: 0.34,
    metalness: 0.9,
  },
  chrome: {
    roughness: 0.12,
    metalness: 1,
  },
  glass: {
    roughness: 0.08,
    metalness: 0,
  },
  screen: {
    roughness: 0.2,
    metalness: 0.05,
  },
  screen_on: {
    roughness: 0.16,
    metalness: 0.05,
  },
  emissive: {
    roughness: 0.28,
    metalness: 0,
  },
  concrete: {
    roughness: 0.86,
    metalness: 0,
  },
  asphalt: {
    roughness: 0.92,
    metalness: 0,
  },
  masonry: {
    roughness: 0.82,
    metalness: 0,
  },
  rubber: {
    roughness: 0.76,
    metalness: 0,
  },
  road_paint: {
    roughness: 0.58,
    metalness: 0,
  },
  painted_metal: {
    roughness: 0.38,
    metalness: 0.62,
    clearcoat: 0.12,
  },
};

register_tool(
  "material_get",
  "Inspect one cached material by name or path, including all scalar properties and texture slots.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
  },
  "material_get",
  { annotations: read_only, outputSchema: output_schemas.material },
);

register_tool(
  "material_create",
  "Create, save, and cache a new material file in edit mode.",
  {
    path: z.string(),
    name: z.string().optional(),
  },
  "material_create",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  "material_set_property",
  "Set one scalar material property in edit mode. Use material_get to inspect valid property names. Glass uses color_a, ior, absorption, and thickness; transmission and transparency are accepted as inverted color_a.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    property: z.string(),
    value: z.number(),
  },
  "material_set_property",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

const texture_layer_schema = z.object({
  type: z.enum([
    "fill",
    "linear_gradient",
    "radial_gradient",
    "noise",
    "checker",
    "stripes",
    "bricks",
    "tiles",
    "spots",
    "scratches",
    "shape",
    "text",
  ]),
  blend: z.enum([
    "normal",
    "multiply",
    "screen",
    "overlay",
    "add",
    "subtract",
    "difference",
    "darken",
    "lighten",
  ]).optional(),
  color: z.union([z.string(), vector4]).optional(),
  color_b: z.union([z.string(), vector4]).optional(),
  opacity: z.number().min(0).max(1).optional(),
  value_as_alpha: z.boolean().optional(),
  invert: z.boolean().optional(),
  scale_x: z.number().optional(),
  scale_y: z.number().optional(),
  offset_x: z.number().optional(),
  offset_y: z.number().optional(),
  rotation: z.number().optional(),
  noise: z.enum(["value", "perlin", "ridged", "worley"]).optional(),
  frequency: z.number().min(0.25).max(256).optional(),
  octaves: z.number().int().min(1).max(8).optional(),
  lacunarity: z.number().min(1.05).max(4).optional(),
  gain: z.number().min(0.05).max(0.95).optional(),
  warp: z.number().min(0).max(1).optional(),
  contrast: z.number().min(0.01).max(8).optional(),
  brightness: z.number().min(-1).max(1).optional(),
  count_x: z.number().min(1).max(256).optional(),
  count_y: z.number().min(1).max(256).optional(),
  mortar: z.number().min(0).max(0.45).optional(),
  row_offset: z.number().min(0).max(1).optional(),
  variation: z.number().min(0).max(1).optional(),
  angle: z.number().optional(),
  duty: z.number().min(0.02).max(0.98).optional(),
  density: z.number().min(0.01).max(1).optional(),
  sharpness: z.number().min(0.05).max(8).optional(),
  shape: z.enum(["rectangle", "rounded_rectangle", "ellipse", "polygon", "line"]).optional(),
  x: z.number().optional(),
  y: z.number().optional(),
  width: z.number().optional(),
  height: z.number().optional(),
  corner: z.number().optional(),
  thickness: z.number().optional(),
  points: z.array(z.number()).optional(),
  text: z.string().optional(),
  font: z.string().optional(),
  font_size: z.number().min(0.01).max(1).optional(),
  letter_spacing: z.number().optional(),
  line_spacing: z.number().optional(),
  align: z.enum(["left", "center", "right"]).optional(),
  relief: z.number().min(-1).max(1).optional(),
  roughness: z.number().min(0).max(1).optional(),
  roughness_b: z.number().min(0).max(1).optional(),
  metalness: z.number().min(0).max(1).optional(),
  occlusion: z.number().min(0).max(1).optional(),
  clip_low: z.number().min(0).max(1).optional(),
  clip_high: z.number().min(0).max(1).optional(),
});

const texture_generate_args = {
  name: z.string().optional(),
  path: z.string().optional(),
  layers: z.array(texture_layer_schema).min(1).max(24),
  width: z.number().int().min(32).max(2048).optional(),
  height: z.number().int().min(32).max(2048).optional(),
  seed: z.number().int().min(0).optional(),
  seamless: z.boolean().optional(),
  normal_strength: z.number().min(0).max(8).optional(),
  normal_bevel: z.number().min(0).max(16).optional(),
  base_roughness: z.number().min(0).max(1).optional(),
  base_metalness: z.number().min(0).max(1).optional(),
  library_asset: z.boolean().optional(),
  material_path: z.string().optional(),
};

register_tool(
  "texture_generate",
  [
    "Composite a texture from procedural layers and always write color and roughness maps, plus normal and packed maps when layers carry relief, varying roughness, metalness or occlusion.",
    "Layers stack bottom to top. Use fill and noise for surfaces, bricks, tiles, stripes and checker for repeating structure, spots and scratches for wear, shape and text for labels and decals.",
    "Colors accept #rrggbb, #rrggbbaa, or rgba arrays in either zero to one or zero to 255 range. Give a layer color and color_b to tint it by its pattern value.",
    "Set relief for bumps, roughness and roughness_b for surface finish, and metalness for metal. Pass material_path to attach every generated map to that material.",
    "For cloth, paper, leather and other continuous surfaces, relief must come from smooth noise. Never put relief on checker, tiles, bricks or stripes unless visible seams or grooves are explicitly required, because their periodic boundaries become grooves in the normal map. Hard relief edges are softened over normal_bevel texels (at 512, default 3) so a groove lights as a bevel rather than a hairline, pass 0 for razor edges.",
    "The response reports mean color, contrast and seam_error so a tiling texture can be tuned without looking at it.",
  ].join(" "),
  texture_generate_args,
  "texture_generate",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_local_tool(
  "material_textured_create",
  {
    description: [
      "Create a material and generate its textures in one call, attaching color, roughness, normal and packed maps.",
      "roughness and metalness are baked into the maps (the material scalars stay 1 and multiply the maps).",
      "clearcoat, clearcoat_roughness, ior, sheen and tiling are applied to the material after the maps are attached, so a glaze or varnish keeps its highlight.",
      "Also supports glass absorption/thickness, emission, anisotropy rotation, flakes/pearl/coat tint and texture transforms. height is texture pixels; displacement_height controls material displacement.",
      "Returns the resolved material_path, use that path for every later material call.",
    ].join(" "),
    inputSchema: {
      ...texture_generate_args,
      ...Object.fromEntries([...textured_material_scalar_keys]
        .filter((key) => key !== "height")
        .map((key) => [key, z.number().optional()])),
      displacement_height: z.number().min(0).optional().describe("material displacement multiplier; height is texture pixel height"),
      color: vector4.optional().describe("linear RGBA albedo multipliers"),
      base_color: vector4.optional(),
      name: z.string(),
      material_path: z.string().optional(),
      texture_name: z.string().optional(),
      texture_path: z.string().optional(),
      tiling: z.number().min(0.1).max(100).optional(),
      roughness: z.number().min(0).max(1).optional(),
      metalness: z.number().min(0).max(1).optional(),
      color_r: z.number().min(0).max(1).optional(),
      color_g: z.number().min(0).max(1).optional(),
      color_b: z.number().min(0).max(1).optional(),
      color_a: z.number().min(0).max(1).optional(),
      clearcoat: z.number().min(0).max(1).optional(),
      clearcoat_roughness: z.number().min(0).max(1).optional(),
      ior: z.number().min(1).max(3).optional(),
      sheen: z.number().min(0).max(1).optional(),
      anisotropic: z.number().min(0).max(1).optional(),
      subsurface_scattering: z.number().min(0).max(1).optional(),
      subsurface_radius: z.number().min(0).max(0.05).optional().describe("meters light travels under the surface, skin is about 0.0015, 0 keeps the cheap wrapped diffuse"),
      subsurface_color_r: z.number().min(0).max(1).optional().describe("red travel distance as a fraction of subsurface_radius, skin is 1, 0.35, 0.18"),
      subsurface_color_g: z.number().min(0).max(1).optional(),
      subsurface_color_b: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) =>
  {
    const material = await send_engine_command(
      "material_create",
      {
        path: args.material_path ?? material_file_name(args.name),
        name: args.name,
      },
    );
    if (!material.ok)
    {
      return tool_result(material);
    }

    // the engine resolves a bare file name into the mcp materials folder and reports the full
    // path under material.resource.path, the bare name is not addressable afterwards
    const material_path =
      material.material?.resource?.path ??
      material.resource?.path ??
      material.material?.path ??
      args.material_path ??
      material_file_name(args.name);
    const texture = await send_engine_command(
      "texture_generate",
      {
        name: args.texture_name ?? args.name,
        path: args.texture_path,
        layers: args.layers,
        width: args.width,
        height: args.height,
        seed: args.seed,
        seamless: args.seamless,
        normal_strength: args.normal_strength,
        normal_bevel: args.normal_bevel,
        base_roughness:
          args.base_roughness ??
          args.roughness,
        base_metalness:
          args.base_metalness ??
          args.metalness,
        library_asset: args.library_asset,
        material_path,
      },
    );
    if (!texture.ok)
    {
      return tool_result({
        ok: false,
        error: texture.error ?? "texture generation failed",
        material_path,
        texture,
      });
    }

    // scalars go on after the maps, attaching a map rewrites its multiplier and only material
    // properties may reach material_set_property, generation arguments are not
    const scalars = textured_material_scalars(args);
    const applied = [];
    for (const [property, value] of Object.entries(scalars))
    {
      const result = await send_engine_command("material_set_property", { path: material_path, property, value });
      if (!result.ok)
      {
        return tool_result({
          ok: false,
          error: `${property}: ${result.error ?? "material property failed"}`,
          material_path,
          texture,
          applied_properties: applied,
        });
      }
      applied.push(property);
    }

    return tool_result({
      ok: true,
      material_path,
      texture,
      applied_properties: applied,
    });
  },
);

register_tool(
  "material_set_texture",
  "Set one material texture slot in edit mode by texture type, path, and optional slot.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    texture_type: material_texture_type,
    texture_path: z.string(),
    slot: z.number().int().min(0).max(3).optional(),
  },
  "material_set_texture",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  "material_apply_preset",
  "Apply a complete engine paint or surface preset to a cached material. Paint presets accept a linear RGBA color.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    kind: z.enum(["paint", "surface"]),
    preset: z.enum([
      "gloss_solid",
      "metallic",
      "satin",
      "matte",
      "pearl",
      "candy",
      "chameleon",
      "glass_clear",
      "glass_tinted",
      "headlight_lens",
      "taillight_lens",
      "rubber",
      "carbon_fiber",
      "chrome",
      "polished_metal",
      "brake_disc",
      "leather",
      "black_plastic",
      "emissive_red",
      "emissive_white",
    ]),
    color: vector4.optional(),
  },
  "material_apply_preset",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  "material_semantic_create",
  "Create or update one reusable semantic material. Colors are linear RGBA. Prefer material_palette_create for a coordinated room palette.",
  {
    path: z.string(),
    semantic: semantic_material,
    color: vector4.optional(),
  },
  "material_semantic_create",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_local_tool(
  "material_palette_create",
  {
    title: "material palette create",
    description: "Create a coordinated reusable material palette for a generated scene. Returns material names and paths ready for compound_create parts.",
    inputSchema: {
      theme: z.enum(["cozy", "neutral", "cool", "vibrant", "industrial", "retail", "aviation"]).optional(),
      directory: z.string().optional(),
      prefix: z.string().optional(),
      semantics: z.array(semantic_material).min(1).max(17).optional(),
      accent_ratio: z.number().min(0.05).max(0.35).optional(),
      texture_scale: z.number().min(0.1).max(100).optional(),
      roughness_bias: z.number().min(-0.5).max(0.5).optional(),
      wear: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async ({
    theme = "cozy",
    directory = "cache/mcp/blockout/materials",
    prefix = "palette",
    accent_ratio = 0.12,
    texture_scale = 1,
    roughness_bias = 0,
    wear = 0,
    semantics = [
      "painted_wall",
      "wood",
      "black_plastic",
      "fabric",
      "metal",
      "glass",
      "screen",
      "screen_on",
      "emissive",
      "concrete",
      "painted_metal",
    ],
  }) =>
  {
    const palette = [];
    const base_directory = directory.replace(/[\\/]+$/g, "");
    for (const semantic of semantics)
    {
      const srgb = palette_themes[theme][semantic];
      const result = await send_engine_command(
        "material_semantic_create",
        {
          path: `${base_directory}/${safe_asset_name(prefix)}_${semantic}.xml`,
          semantic,
          color: srgb ? srgb_to_linear(srgb) : undefined,
        },
      );
      if (!result.ok)
      {
        return tool_result({
          ...result,
          palette,
          failed_semantic: semantic,
        });
      }
      palette.push({
        semantic,
        material: result.material,
      });
      const finish = semantic_finish_rules[semantic] ?? {};
      const properties = {
        ...finish,
        roughness: finish.roughness === undefined
          ? undefined
          : Math.max(0, Math.min(1, finish.roughness + roughness_bias)),
        texture_tiling_x: texture_scale,
        texture_tiling_y: texture_scale,
        color_variation_from_instance:
          wear * 0.08,
      };
      for (const [property, value] of Object.entries(properties))
      {
        if (value === undefined)
        {
          continue;
        }
        const configured = await send_engine_command(
          "material_set_property",
          {
            path:
              `${base_directory}/${safe_asset_name(prefix)}_${semantic}.xml`,
            property,
            value,
          },
        );
        if (!configured.ok)
        {
          return tool_result({
            ...configured,
            palette,
            failed_semantic: semantic,
            failed_property: property,
          });
        }
      }
    }

    return tool_result({
      ok: true,
      theme,
      palette,
      count: palette.length,
      art_direction: {
        accent_ratio,
        texture_scale,
        roughness_bias,
        wear,
      },
    });
  },
);
