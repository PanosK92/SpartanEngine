/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

// Keep the source tree and editor installation independent of the selected world's files.
export const engine_root = fileURLToPath(new URL("../../../", import.meta.url)).replace(/[\\/]$/, "");

function requested_root()
{
  const options = process.argv.slice(2).filter((arg) => arg === "--project-root" || arg.startsWith("--project-root="));
  if (options.length > 1 || options[0] === "--project-root")
  {
    throw new Error("expected one --project-root=<absolute directory>");
  }
  return options[0]?.slice("--project-root=".length) ?? process.env.SPARTAN_PROJECT_ROOT;
}

function contains(root, candidate)
{
  const relative = path.relative(root, candidate);
  return !path.isAbsolute(relative) && relative !== ".." && !relative.startsWith(".." + path.sep);
}

function checked_root(value)
{
  if (!path.isAbsolute(value) || (process.platform === "win32" && path.parse(value).root.length === 1))
  {
    throw new Error("SPARTAN_PROJECT_ROOT or --project-root must be an absolute directory");
  }
  const root = fs.realpathSync.native(value);
  const worlds = path.join(root, "worlds");
  if (!fs.lstatSync(worlds).isDirectory())
  {
    throw new Error("expected a local worlds directory in " + root);
  }
  return root;
}

const requested = requested_root();
export const project_selected = requested !== undefined;
export const project_root = project_selected ? checked_root(requested) : engine_root;
const worlds = path.join(project_root, "worlds");

export function world_path(file)
{
  return path.resolve(project_root, file);
}

export function checked_world(file, must_exist = true)
{
  const resolved = world_path(file);
  const existing = must_exist || fs.lstatSync(resolved, { throwIfNoEntry: false }) ? resolved : path.dirname(resolved);
  if (path.extname(resolved).toLowerCase() !== ".world" || !contains(worlds, resolved) ||
      !contains(worlds, fs.realpathSync.native(existing)) || (must_exist && !fs.statSync(resolved).isFile()))
  {
    throw new Error("expected a .world file in " + worlds);
  }
  return resolved;
}

export const start_world = process.env.SPARTAN_START_WORLD ? checked_world(process.env.SPARTAN_START_WORLD) : null;

// Preserve the default adapter's post-launch world_load when no project is selected.
export function startup_world(override)
{
  if (!override) return start_world;
  return project_selected ? checked_world(override) : null;
}

export function project_arguments(world = null)
{
  const args = project_selected ? ["--project-root=" + project_root] : [];
  if (world)
  {
    args.push("--world", path.relative(project_root, world_path(world)).replaceAll("\\", "/"));
  }
  return args;
}
