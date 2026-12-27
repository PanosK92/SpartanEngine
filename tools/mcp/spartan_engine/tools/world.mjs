/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { send_engine_command } from "../core/engine_session.mjs";
import { destructive_tool, edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { output_schemas, structured_error } from "../schemas.mjs";
import { vector3 } from "./shapes.mjs";

register_tool("world_summary", "Read the current world name, path, counts, environment, and bounds.", {}, "world_summary", {
  annotations: read_only,
  outputSchema: output_schemas.world_summary,
});

register_tool(
  "world_resource_directory_get",
  "Read the active world resource directory and shared MCP library paths.",
  {},
  "world_resource_directory_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.generic,
  },
);

register_tool(
  "world_load",
  "Load an absolute .world file path.",
  {
    path: z.string(),
  },
  "world_load",
  { annotations: destructive_tool },
);

register_tool(
  "world_save",
  "Save the current world and automatically prune owned meshes, materials and textures that the world no longer references.",
  {
    path: z.string().optional(),
  },
  "world_save",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "world_resources_clean",
  "Save the current world, remove unreferenced assets owned by this world, include removals from the immediately preceding automatic save, and report any files that could not be deleted.",
  {},
  "world_resources_clean",
  {
    annotations: destructive_tool,
    outputSchema: output_schemas.generic,
  },
);

register_tool(
  "world_set_environment",
  "Set world time of day, wind, puddliness, rain, or description in edit mode. puddliness 0 to 1 pools standing water on terrain and roads, low spots fill first. rain 0 to 1 is stored on the directional light: clouds close in, exposed surfaces soak within seconds, puddles fill over about a minute, drops fall around the camera and rain is heard; covered areas stay dry.",
  {
    time_of_day: z.number().min(0).max(1).optional().describe("fraction of the UTC day (0.5 is 12:00 UTC, local solar time is UTC plus longitude / 15 hours); also rotates the directional light"),
    wind: vector3.optional(),
    puddliness: z.number().min(0).max(1).optional(),
    rain: z.number().min(0).max(1).optional(),
    description: z.string().optional(),
  },
  "world_set_environment",
  { annotations: edit_tool, outputSchema: output_schemas.world_summary },
);

register_tool(
  "world_raycast",
  "Cast a ray against static world physics and return the hit position, normal, distance, and entity.",
  {
    origin: vector3,
    direction: vector3,
    max_distance: z.number().positive().optional(),
  },
  "world_raycast",
  { annotations: read_only, outputSchema: output_schemas.world_raycast },
);

register_local_tool(
  "world_raycast_grid",
  {
    description: "Cast a grid of downward rays over a rectangle in a frame rotated by yaw_degrees around center (local u along the rotated x axis, v along the rotated z axis) and report what each ray hit. Use it to audit ground coverage, e.g. find spots where terrain tiles poke through an authored surface. Returns per-entity hit counts, the hits whose entity name matches flag_pattern (default terrain tiles) and the misses.",
    inputSchema: {
      center: vector3,
      yaw_degrees: z.number().optional(),
      u_range: z.tuple([z.number(), z.number()]),
      v_range: z.tuple([z.number(), z.number()]),
      step: z.number().positive(),
      origin_y: z.number().optional(),
      max_distance: z.number().positive().optional(),
      flag_pattern: z.string().optional(),
      include_all: z.boolean().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async ({ center, yaw_degrees = 0, u_range, v_range, step, origin_y, max_distance, flag_pattern = "^(tile_|terrain_detail_|terrain)", include_all = false }) =>
  {
    const count_u = Math.floor((u_range[1] - u_range[0]) / step) + 1;
    const count_v = Math.floor((v_range[1] - v_range[0]) / step) + 1;
    if (count_u * count_v > 4096)
    {
      return tool_result(structured_error(`grid has ${count_u * count_v} rays, the limit is 4096, raise step`, { code: "invalid_arguments" }));
    }

    const yaw = (yaw_degrees * Math.PI) / 180;
    const cos_yaw = Math.cos(yaw);
    const sin_yaw = Math.sin(yaw);
    const start_y = origin_y ?? center[1] + 100;
    const distance = max_distance ?? start_y - center[1] + 200;
    const flag = new RegExp(flag_pattern);
    const counts = {};
    const flagged = [];
    const misses = [];
    const samples = [];
    for (let i = 0; i < count_u; i++)
    {
      for (let j = 0; j < count_v; j++)
      {
        const u = u_range[0] + i * step;
        const v = v_range[0] + j * step;
        const x = center[0] + cos_yaw * u + sin_yaw * v;
        const z = center[2] - sin_yaw * u + cos_yaw * v;
        const hit = await send_engine_command("world_raycast", { origin: [x, start_y, z], direction: [0, -1, 0], max_distance: distance });
        const sample = { u, v, x: +x.toFixed(2), z: +z.toFixed(2) };
        if (!hit?.ok || !hit.hit)
        {
          misses.push(sample);
          continue;
        }

        const name = hit.entity_name ?? "";
        sample.y = +hit.position[1].toFixed(3);
        sample.entity = name;
        sample.entity_id = hit.entity_id;
        counts[name] = (counts[name] ?? 0) + 1;
        if (flag.test(name))
        {
          flagged.push(sample);
        }
        if (include_all)
        {
          samples.push(sample);
        }
      }
    }

    return tool_result({ ok: true, rays: count_u * count_v, hit_counts: counts, flagged_count: flagged.length, flagged, misses, ...(include_all ? { samples } : {}) });
  },
);
