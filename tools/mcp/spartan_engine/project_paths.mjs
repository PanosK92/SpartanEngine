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
export const engine_binaries = path.join(engine_root, "binaries");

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
  for (const name of ["binaries/project", "worlds"])
  {
    const dir = path.join(root, name);
    if (!fs.statSync(dir).isDirectory() || !contains(root, fs.realpathSync.native(dir)))
    {
      throw new Error("expected project directory " + dir);
    }
  }
  return root;
}

const requested = requested_root();
export const project_selected = requested !== undefined;
export const project_root = project_selected ? checked_root(requested) : engine_root;
export const binaries_directory = path.join(project_root, "binaries");

export function world_path(file)
{
  // User configuration can name a world from the checkout or the editor working directory.
  const from = /^(?:\.[\\/])?(?:worlds|binaries)[\\/]/i.test(file) ? project_root : binaries_directory;
  return path.resolve(from, file);
}

export function checked_world(file, must_exist = true)
{
  const resolved = world_path(file);
  const existing = must_exist || fs.existsSync(resolved) ? resolved : path.dirname(resolved);
  if (path.extname(resolved).toLowerCase() !== ".world" || !contains(project_root, resolved) ||
      !contains(project_root, fs.realpathSync.native(existing)) || (must_exist && !fs.statSync(resolved).isFile()))
  {
    throw new Error("expected a .world file in " + project_root);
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
    args.push("--world", path.relative(binaries_directory, world).replaceAll("\\", "/"));
  }
  return args;
}
