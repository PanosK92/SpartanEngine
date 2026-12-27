/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// screenshots of the scene and of Mesh Doctor, waited for until they exist

import fs from "node:fs/promises";
import { resolve_readable_path } from "../shared_codebase.mjs";

export async function wait_for_screenshot(file_path, wait_ms = 5000)
{
  const requested_path = await screenshot_file_path(file_path);
  const deadline = Date.now() + wait_ms;
  while (Date.now() < deadline)
  {
    try
    {
      if ((await fs.stat(requested_path)).size > 0) return true;
    }
    catch
    {
    }
    await new Promise((resolve) => setTimeout(resolve, 100));
  }
  return false;
}

async function screenshot_file_path(file_path)
{
  return resolve_readable_path(String(file_path ?? "").replaceAll("\\", "/"));
}

async function review_mesh_doctor(run, args, asset_id, current = null)
{
  if (!asset_id)
  {
    return { ok: false, error: "select or register a mesh or prefab in Mesh Doctor before visual review" };
  }
  const selected = await run.tool("mesh_doctor_select", { asset_id }, 10000);
  if (!selected.ok)
  {
    return selected;
  }
  if (current?.path && selected.loaded_path !== current.path)
  {
    return {
      ok: false,
      error: "Mesh Doctor loaded a different asset file",
      expected_path: current.path,
      loaded_path: selected.loaded_path,
    };
  }
  if (/\.(mesh|prefab)$/i.test(selected.loaded_path ?? "") && Number(selected.vertex_count ?? 0) <= 0)
  {
    return { ok: false, error: "current asset has no previewable geometry", loaded_path: selected.loaded_path };
  }

  const requested_views = Array.isArray(args.views) ? args.views : ["perspective"];
  const views = [];
  for (const view of requested_views.slice(0, 4))
  {
    const camera = await run.tool("mesh_doctor_set_view", { view, zoom: args.zoom ?? 1 }, 10000);
    if (!camera.ok)
    {
      return { ...camera, views };
    }
    const screenshot = await run.tool(
      "mesh_doctor_screenshot",
      { path: `asset_${asset_id}_current_${view}.png`, width: args.width ?? 768, height: args.height ?? 768 },
      10000,
    );
    if (screenshot.ok && screenshot.async && screenshot.path)
    {
      const expected_generation = Number(screenshot.generation ?? 0);
      if (expected_generation <= 0)
      {
        screenshot.ok = false;
        screenshot.error = "Mesh Doctor did not return a renderer generation";
      }
      screenshot.ready = await wait_for_screenshot(screenshot.path, 10000);
      if (!screenshot.ready)
      {
        screenshot.ok = false;
        screenshot.error = "Mesh Doctor screenshot was not written within 10 seconds";
      }
      if (screenshot.ok)
      {
        const renderer_status = await run.tool("mesh_doctor_status", {}, 10000);
        if (!renderer_status.ok || Number(renderer_status.renderer_generation ?? 0) < expected_generation)
        {
          screenshot.ok = false;
          screenshot.error = "Mesh Doctor renderer generation was not ready";
        }
        else if (current?.path && renderer_status.loaded_path !== current.path)
        {
          screenshot.ok = false;
          screenshot.error = "Mesh Doctor changed assets during renderer capture";
        }
      }
    }
    views.push({ view, camera, screenshot });
    if (!screenshot.ok)
    {
      return { ...screenshot, views };
    }
  }
  return { ok: true, target: "mesh_doctor", asset_id, loaded_path: selected.loaded_path, views };
}

export async function capture_mesh_doctor_review(run, root_id, label)
{
  const preview = await run.tool("mesh_doctor_preview_entity", { id: root_id }, 10000);
  if (!preview.ok)
  {
    return { ok: false, path: "", error: preview.error ?? "asset preview failed" };
  }
  const camera = await run.tool("mesh_doctor_set_view", { view: "perspective", zoom: 1 }, 10000);
  if (!camera.ok)
  {
    return { ok: false, path: "", error: camera.error ?? "mesh doctor camera failed" };
  }
  const screenshot = await run.tool(
    "mesh_doctor_screenshot",
    { path: `asset_${root_id}_${label}.png`, width: 768, height: 768 },
    10000,
  );
  if (!screenshot.ok || !screenshot.path)
  {
    return { ok: false, path: "", error: screenshot.error ?? "mesh doctor screenshot failed" };
  }
  const ready = await wait_for_screenshot(screenshot.path, 12000);
  if (!ready)
  {
    return { ok: false, path: "", error: "mesh doctor screenshot was not written" };
  }
  const disk_path = await screenshot_file_path(screenshot.path);
  return { ok: Boolean(disk_path), path: disk_path };
}

export async function review_scene(run, args)
{
  const id = args.id ?? args.root_id;
  const requested_views = Array.isArray(args.views) ? args.views : ["perspective", "top"];
  const view_aliases = { side: "right", driver_level: "perspective", interior: "perspective" };
  const views = [];
  for (const requested_view of requested_views.slice(0, 4))
  {
    const view = view_aliases[requested_view] ?? requested_view;
    const camera = await run.tool("viewport_frame", { id, view, padding: args.padding ?? 1.2 });
    if (!camera.ok)
    {
      return { ...camera, views };
    }
    await new Promise((resolve) => setTimeout(resolve, 350));
    const screenshot = await run.tool(
      "screenshot_take",
      { name: `scene_review_${requested_view}_${Date.now()}`, include_ui: false },
    );
    if (screenshot.ok && screenshot.path)
    {
      screenshot.ready = await wait_for_screenshot(screenshot.path, args.wait_ms ?? 5000);
    }
    views.push({ view: requested_view, camera, screenshot });
  }
  return { ok: views.every((entry) => entry.camera.ok && entry.screenshot.ok && entry.screenshot.ready), views };
}
