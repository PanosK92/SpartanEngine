/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import fs from "node:fs/promises";
import path from "node:path";
import { z } from "zod";
import { png_decode, png_encode_rgb } from "../agent_toolkit.mjs";
import { send_engine_command } from "../core/engine_session.mjs";
import { edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { project_root } from "../project_paths.mjs";
import { normalize_result, output_schemas } from "../schemas.mjs";
import { local_asset_path } from "../world_resources.mjs";
import { vector3 } from "./shapes.mjs";
import { agent_toolkit } from "./workflow.mjs";

register_tool("camera_snapshot", "Read the live editor camera position and basis vectors for camera-relative placement.", {}, "camera_snapshot", {
  annotations: read_only,
  outputSchema: output_schemas.camera_snapshot,
});

register_tool(
  "camera_set_view",
  "Set the camera position and rotation in edit or paused play mode, or look at a target point. In play mode (running or paused) with the first person player camera this teleports the player: position is the eye position and the controller capsule moves with it. Exit an occupied car first to release its chase camera. look_at is an alias for target.",
  {
    position: vector3.optional(),
    rotation_euler: vector3.optional(),
    target: vector3.optional(),
    look_at: vector3.optional(),
  },
  "camera_set_view",
  { annotations: edit_tool, outputSchema: output_schemas.camera_snapshot },
);

register_local_tool("restir_radiance_capture", {
  title: "ReSTIR radiance capture",
  description: "Queue a linear EXR of raw ReSTIR diffuse or specular output before denoising and display processing. Diffuse RGB is albedo-demodulated; alpha is a hit-distance guide, not opacity. The file is written asynchronously; use a unique filename and wait for it before reading. Intended for estimator convergence comparisons with r.restir_pt_reference.",
  inputSchema: {
    path: z.string().describe("EXR filename inside the engine screenshots directory"),
    specular: z.boolean().optional(),
  },
  annotations: edit_tool,
}, async (args) =>
{
  const minimized = await agent_toolkit.minimized_error();
  if (minimized) return tool_result(minimized);
  return tool_result(await send_engine_command("screenshot_take", {
    path: args.path,
    source: args.specular ? "restir_specular" : "restir_diffuse",
  }));
});

async function crop_png(buffer, region, source_path)
{
  const image  = png_decode(buffer);
  const x      = Math.min(image.width - 1, Math.floor(region.x * image.width));
  const y      = Math.min(image.height - 1, Math.floor(region.y * image.height));
  const width  = Math.max(1, Math.min(image.width - x, Math.round(region.width * image.width)));
  const height = Math.max(1, Math.min(image.height - y, Math.round(region.height * image.height)));
  const rgb    = Buffer.alloc(width * height * 3);
  for (let row = 0; row < height; row++)
  {
    for (let column = 0; column < width; column++)
    {
      const source      = ((y + row) * image.width + x + column) * 4;
      const destination = (row * width + column) * 3;
      rgb[destination]     = image.pixels[source];
      rgb[destination + 1] = image.pixels[source + 1];
      rgb[destination + 2] = image.pixels[source + 2];
    }
  }
  const cropped   = png_encode_rgb(width, height, rgb);
  const crop_path = source_path.replace(/\.png$/i, "") + "_crop.png";
  await fs.writeFile(crop_path, cropped);
  return { buffer: cropped, path: crop_path, x, y, width, height };
}

register_local_tool("screenshot_take", {
  title: "screenshot take",
  description: "Request a renderer screenshot and return the target PNG path. If the async save completes within wait_ms, the PNG is also returned as image content. wait_ms only bounds how long to wait for the file; settle_ms delays the capture itself so a camera move, temporal accumulation or a world load can settle first. Pass ui true to capture the whole editor window with its ImGui panels instead of the pre-tonemap scene (same as cvar r.screenshot_ui 1). crop returns a full resolution region instead of the whole frame (x, y, width, height as 0-1 fractions of the image), saved next to the PNG as <name>_crop.png.",
  inputSchema: {
    path: z.string().optional().describe("png path inside the engine screenshots directory"),
    wait_ms: z.number().int().min(0).max(10000).optional().describe("how long to wait for the saved file, default 2500"),
    settle_ms: z.number().int().min(0).max(30000).optional().describe("delay before the capture is requested"),
    ui: z.boolean().optional().describe("capture the full editor window, ui included"),
    crop: z.object({
      x: z.number().min(0).max(1),
      y: z.number().min(0).max(1),
      width: z.number().gt(0).max(1),
      height: z.number().gt(0).max(1),
    }).optional().describe("region to return, as 0-1 fractions of the image"),
  },
  outputSchema: output_schemas.screenshot_take,
  annotations: edit_tool,
}, async (args) =>
{
  const minimized = await agent_toolkit.minimized_error();
  if (minimized)
  {
    return tool_result(minimized);
  }
  if (args.settle_ms)
  {
    await new Promise((resolve) => setTimeout(resolve, args.settle_ms));
  }
  let requested_path = args.path?.replaceAll("\\", "/");
  if (
    requested_path &&
    (!requested_path.startsWith("cache/mcp/blockout/thumbnails/") || requested_path.split("/").includes(".."))
  )
  {
    requested_path = `cache/mcp/blockout/thumbnails/${path.posix.basename(requested_path)}`;
  }
  if (requested_path && !requested_path.toLowerCase().endsWith(".png"))
  {
    requested_path += ".png";
  }
  let previous_file = null;
  if (requested_path)
  {
    try
    {
      const stat = await fs.stat(local_asset_path(project_root, requested_path));
      previous_file = {
        modified_ms: stat.mtimeMs,
        size: stat.size,
      };
    }
    catch
    {
    }
  }

  const request_started_ms = Date.now();
  // the engine reads r.screenshot_ui when the request is queued, so it can be restored right after
  let previous_ui = null;
  if (args.ui !== undefined)
  {
    const cvar = await send_engine_command("cvar_get", { name: "r.screenshot_ui" });
    previous_ui = cvar.ok ? String(cvar.value ?? "0") : "0";
    await send_engine_command("cvar_set", { name: "r.screenshot_ui", value: args.ui ? "1" : "0" });
  }
  const result = await send_engine_command("screenshot_take", { path: requested_path });
  if (previous_ui !== null)
  {
    await send_engine_command("cvar_set", { name: "r.screenshot_ui", value: previous_ui });
  }
  if (!result.ok || !result.path)
  {
    return tool_result(result);
  }

  const wait_ms = args.wait_ms ?? 2500;
  const deadline = Date.now() + wait_ms;
  let image_buffer = null;
  while (Date.now() <= deadline)
  {
    try
    {
      const stat = await fs.stat(result.path);
      const is_fresh = previous_file
        ? (stat.mtimeMs > previous_file.modified_ms || stat.size !== previous_file.size)
        : stat.mtimeMs >= request_started_ms - 5;
      if (is_fresh)
      {
        image_buffer = await fs.readFile(result.path);
        break;
      }
    }
    catch
    {
    }
    await new Promise((resolve) => setTimeout(resolve, 100));
  }

  let crop = null;
  if (image_buffer && args.crop)
  {
    try
    {
      crop = await crop_png(image_buffer, args.crop, result.path);
      image_buffer = crop.buffer;
    }
    catch (error)
    {
      crop = { error: `crop failed: ${error.message}` };
    }
  }

  const normalized = normalize_result({
    ...result,
    ready: Boolean(image_buffer),
    ...(crop ? { crop: { path: crop.path, x: crop.x, y: crop.y, width: crop.width, height: crop.height, error: crop.error } } : {}),
  });
  const content = [{ type: "text", text: JSON.stringify(normalized) }];
  if (image_buffer)
  {
    content.push({
      type: "image",
      mimeType: "image/png",
      data: image_buffer.toString("base64"),
    });
  }

  return {
    structuredContent: normalized,
    content,
    isError: false,
  };
});

register_tool(
  "viewport_frame",
  "Frame the complete render component hierarchy of the current selection or a specific entity. Fits every subtree AABB corner to the horizontal and vertical camera FOV with explicit padding.",
  {
    id: z.string().optional(),
    view: z.enum(["perspective", "front", "back", "left", "right", "top"]).optional(),
    padding: z.number().min(1).max(4).optional(),
  },
  "viewport_frame",
  { annotations: edit_tool, outputSchema: output_schemas.camera_snapshot },
);
