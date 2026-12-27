/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { edit_tool, read_only, register_tool } from "../core/registry.mjs";

register_tool(
  "terrain_create",
  "Create a flat terrain in edit mode, the same start as Create flat terrain in the Terrain panel: a Terrain entity centered on the origin with resolution samples per axis, scale meters apart (size = (resolution - 1) * scale), at sea_level. Set scale, density and tile_count here, they only apply when the surface is built. The default scatter layers plant trees, rocks and grass over the whole surface, pass spawn_props false for bare ground. Fails when the world already has a terrain unless replace is true, which starts it over flat and drops its sculpt layer. The surface builds in the background (the first one loads every scatter mesh, about half a minute): poll terrain_get until has_heightfield is true and generating is false, then shape it with terrain_sculpt.",
  {
    resolution: z.number().int().min(2).max(4096).optional().describe("samples per axis, default 128"),
    scale: z.number().int().min(1).max(1000).optional().describe("meters between samples, default 25"),
    density: z.number().int().min(1).max(16).optional(),
    tile_count: z.number().int().min(1).max(64).optional().describe("tiles per axis, default 16"),
    sea_level: z.number().optional(),
    spawn_props: z.boolean().optional(),
    replace: z.boolean().optional(),
    name: z.string().optional(),
  },
  "terrain_create",
  { annotations: edit_tool },
);

register_tool(
  "terrain_get",
  "Read the terrain state: whether it has a surface or is still generating, samples per axis, scale, density, tile_count, size in meters, sea level and how many sculpt tiles carry brush work. id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_get",
  { annotations: read_only },
);

register_tool(
  "terrain_sculpt",
  "Sculpt the terrain in edit mode with the brush of the Terrain panel, one dab per point. points is a flat world space x,z list. mode raise or lower moves the ground by amount meters at the center of each dab, flatten pulls it to target_height (amount 10 is all the way, less is partial), smooth averages neighbours (amount 0 to 1, use repeat for more). radius is in meters and should span several samples (see scale in the result), falloff 0 is a hard stamp and 1 fades to the center. repeat applies the whole list again. Terrace pulls heights to multiples of step_height. Paint and erase edit the selected ground layer mask at the given opacity. World saves include both sculpt and paint edits. Returns the height at each point afterwards.",
  {
    id: z.string().optional(),
    mode: z.enum(["raise", "lower", "smooth", "flatten", "terrace", "noise", "restore", "paint", "erase"]).optional(),
    layer: z.number().int().min(0).max(7).optional().describe("enabled ground layer for paint or erase"),
    opacity: z.number().min(0).max(1).optional(),
    tip: z.enum(["round", "ring", "ridge"]).optional(),
    rotation: z.number().optional().describe("tip angle in degrees"),
    stamp: z.string().optional().describe("image file to use as the brush tip"),
    feature_size: z.number().positive().optional().describe("noise wavelength in meters"),
    step_height: z.number().positive().optional().describe("vertical terrace interval in meters"),
    points: z.array(z.number()).min(2).max(4096),
    radius: z.number().positive().optional().describe("meters, default 50"),
    amount: z.number().optional().describe("default 5"),
    falloff: z.number().min(0).max(1).optional().describe("default 0.5"),
    target_height: z.number().optional(),
    repeat: z.number().int().min(1).max(256).optional(),
  },
  "terrain_sculpt",
  {
    annotations: edit_tool,
    map_args: (args) => ({ ...args, points: args.points.join(",") }),
  },
);

register_tool(
  "terrain_scatter_get",
  "Read the terrain scatter layers (vegetation, rocks, grass: up to 12 slots) with every attribute exactly as the world file stores them in <terrain><scatter><layer>, plus instance_count and coverage from the last scatter. kind 0 mesh (placed entities), 1 grass and 2 detail (gpu rings). id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_scatter_get",
  { annotations: read_only },
);

register_tool(
  "terrain_scatter_set",
  "Edit one terrain scatter layer in edit mode. layer is the slot index or layer name, values maps attribute names from terrain_scatter_get to new values (e.g. {density: 600, render_distance: 2400, enabled: true}). Grass/detail layers update instantly; mesh layers start a background rescatter that re-rolls every mesh layer (poll terrain_scatter_get until mesh_rescatter_running is false, then screenshot). rescatter false only stores the values. world_save persists them.",
  {
    id: z.string().optional(),
    layer: z.union([z.number().int().min(0).max(11), z.string()]),
    values: z.record(z.string(), z.union([z.number(), z.boolean(), z.string()])),
    rescatter: z.boolean().optional(),
  },
  "terrain_scatter_set",
  {
    annotations: edit_tool,
    map_args: (args) =>
    {
      const entries = Object.entries(args.values ?? {});
      if (entries.length === 0)
      {
        throw new Error("values must set at least one attribute");
      }
      const mapped = {
        layer: args.layer,
        count: entries.length,
      };
      if (args.id !== undefined)
      {
        mapped.id = args.id;
      }
      if (args.rescatter !== undefined)
      {
        mapped.rescatter = args.rescatter;
      }
      entries.forEach(([name, value], i) =>
      {
        mapped[`attribute_${i}`] = name;
        mapped[`value_${i}`] = value;
      });
      return mapped;
    },
  },
);

register_tool(
  "terrain_layers_get",
  "Read the terrain surface layers (up to 8 slots: meadow, rock, sand, dirt, gravel, snow, forest_floor, moss) with every rule attribute exactly as the world file stores it in <terrain><layers><layer>: slope and height bands, analysis influences, tiling_scale, blend_contrast, parallax (relief in metres, 0 skips the march), normal_strength, clearing, plus layer_quality, snow_amount, wetness, blend_height and the active debug_view. id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_layers_get",
  { annotations: read_only },
);

register_tool(
  "terrain_layers_set",
  "Edit one terrain surface layer and/or the terrain wide surface settings. layer is the slot index or layer name, values maps attribute names from terrain_layers_get to new values (e.g. {parallax: 0.05, normal_strength: 1.3, height_min: 3}). The surface reacts the same frame, scattered props keep their placement until the next scatter. debug_view (off, weights, dominant_layer, curvature, flow, occlusion, insolation, deposition, wear, talus, wetness) works outside edit mode and is never saved. world_save persists the rules.",
  {
    id: z.string().optional(),
    layer: z.union([z.number().int().min(0).max(7), z.string()]).optional(),
    values: z.record(z.string(), z.union([z.number(), z.boolean(), z.string()])).optional(),
    layer_quality: z.number().int().min(1).max(4).optional(),
    snow_amount: z.number().min(0).max(4).optional(),
    wetness: z.number().min(0).max(1).optional(),
    blend_height: z.number().min(0).max(10).optional(),
    debug_view: z.string().optional(),
  },
  "terrain_layers_set",
  {
    annotations: edit_tool,
    map_args: (args) =>
    {
      const { layer, values, ...mapped } = args;
      const entries = Object.entries(values ?? {});
      if ((layer === undefined) !== (entries.length === 0))
      {
        throw new Error("layer and values go together, values must set at least one attribute");
      }
      if (layer !== undefined)
      {
        mapped.layer = layer;
        mapped.count = entries.length;
        entries.forEach(([name, value], i) =>
        {
          mapped[`attribute_${i}`] = name;
          mapped[`value_${i}`] = value;
        });
      }
      return mapped;
    },
  },
);

register_tool(
  "terrain_surface_sample",
  "Sample the terrain at world space points: height, the dominant surface layer the cpu mirror of the shader picks, and the baked analysis channels (curvature, flow, occlusion, insolation, deposition, wear, talus, woodland, prop masks). points is a flat x,z list, up to 256 points. Shader only effects such as grass clearings are not part of the cpu mirror.",
  {
    id: z.string().optional(),
    points: z.array(z.number()).min(2).max(512),
  },
  "terrain_surface_sample",
  {
    annotations: read_only,
    map_args: (args) => ({ ...args, points: args.points.join(",") }),
  },
);
