/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// cameras, screenshots, Mesh Doctor and loading a world

import path from "node:path";
import { assistant_resource_directory } from "../resources.mjs";
import { wait_for_screenshot } from "../reviews.mjs";

async function drive_mesh_doctor({ context, run, command, args })
{
  if (command === "mesh_doctor_screenshot" && context.focused_asset_run && !context.finalizing_asset)
  {
    return { ok: false, deferred: true, error: "focused asset review runs once after final save" };
  }
  if (command === "mesh_doctor_screenshot")
  {
    args = {
      ...args,
      path:
        args.path ?? args.filename ?? args.file ?? args.file_path ?? args.name ??
        `asset_${context.mesh_doctor_asset_id ?? "preview"}.png`,
    };
    delete args.filename;
    delete args.file;
    delete args.file_path;
    delete args.name;
  }
  const result = await run.tool(command, args, 15000);
  if (command === "mesh_doctor_select" && result.ok)
  {
    context.mesh_doctor_asset_id = result.selected_asset_id ?? args.asset_id ?? args.id;
  }

  // the engine deletes the target file, queues a render, and answers before the image exists, because it
  // cannot block the thread that has to draw the frame it is waiting for. scene_visual_review waits for the
  // file, this path did not, so a direct capture answered ready false and whatever read the path next got
  // the leftover from an earlier capture instead of the asset as it is now
  if (command === "mesh_doctor_screenshot" && result.ok && result.ready !== true)
  {
    result.ready = await wait_for_screenshot(result.path ?? args.path, 12000);
    result.async = false;
    if (!result.ready)
    {
      return {
        ...result,
        ok: false,
        error: "Mesh Doctor did not finish rendering the screenshot, the file was never written",
        suggested_action: "confirm an asset is previewing with mesh_doctor_status, then capture again",
      };
    }
  }
  return result;
}

async function load_world({ context, run, command, args })
{
  const result = await run.tool(command, args, 60000);
  if (result.ok)
  {
    context.resource_directory = null;
    await assistant_resource_directory(context);
  }
  return result;
}

// an answer ends the command, undefined hands it on to the engine as it is
export const view_commands = {
  async screenshot_take({ context, run, command, args })
  {
    if (context.focused_asset_run)
    {
      return { ok: false, deferred: true, error: "focused asset review runs once after final save" };
    }
    if (args.path)
    {
      const requested_path = String(args.path).replaceAll("\\", "/");
      const file_name = path.posix.basename(requested_path);
      return run.tool(
        command,
        {
          ...args,
          path:
            requested_path.toLowerCase().startsWith("cache/mcp/blockout/thumbnails/")
              ? requested_path
              : `cache/mcp/blockout/thumbnails/${file_name}`,
        },
        60000,
      );
    }
  },

  async viewport_frame({ context, run, command, args })
  {
    if (context.focused_asset_run)
    {
      const result = await run.tool(
        context.mesh_doctor_asset_id ? "mesh_doctor_set_view" : "mesh_doctor_open",
        context.mesh_doctor_asset_id ? { view: args.view === "side" ? "right" : args.view ?? "perspective" } : {},
        10000,
      );
      return {
        ...result,
        target: "mesh_doctor",
        note:
          context.mesh_doctor_asset_id
            ? "framed in Mesh Doctor"
            : "Mesh Doctor opened; register or select the reusable asset before framing",
      };
    }
    const view_aliases = {
      side: "right",
      driver_height: "perspective",
      driver_level: "perspective",
      interior: "perspective",
    };
    const target_id = args.id ?? args.entity_id;
    if (target_id)
    {
      const selected = await run.tool("entity_select", { id: target_id }, 60000);
      if (!selected.ok)
      {
        return selected;
      }
    }
    return run.tool(
      command,
      { ...args, id: undefined, entity_id: undefined, view: view_aliases[args.view] ?? args.view },
      60000,
    );
  },

  mesh_doctor_open: drive_mesh_doctor,

  mesh_doctor_status: drive_mesh_doctor,

  mesh_doctor_select: drive_mesh_doctor,

  mesh_doctor_preview_entity: drive_mesh_doctor,

  mesh_doctor_set_view: drive_mesh_doctor,

  mesh_doctor_screenshot: drive_mesh_doctor,

  world_load: load_world,

  world_new: load_world,
};
