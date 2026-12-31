/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the generated files a run owns, where they go, when they are saved and registered

import path from "node:path";
import { get_project_root } from "../shared_codebase.mjs";
import { auto_register_world_asset, resolve_world_resource_directory } from "../world_asset_catalog.mjs";
import { focused_command_timeout } from "./limits.mjs";

// commands that change what the asset is made of. a transform or a material property changes how a part
// looks, these change whether the prefab has it at all
const part_changing_commands = new Set([
  "mesh_generate",
  "mesh_generate_batch",
  "mesh_raw_create",
  "render_set_mesh",
  "entity_delete",
  "entity_create_primitive",
  "entity_create_primitive_batch",
  "entity_set_parent",
  "compound_create",
]);

export const resource_writing_commands = new Set([
  "material_create",
  "material_semantic_create",
  "material_palette_create",
  "material_textured_create",
  "textured_material_create",
  "mesh_generate",
  "mesh_generate_batch",
  "mesh_raw_create",
  "entity_make_game_ready",
  "texture_generate",
  "prefab_save",
  "compound_create",
  "construction_grammar_create",
  "detail_pattern_create",
  "screenshot_take",
  "mesh_doctor_screenshot",
  "world_asset_register",
]);

export async function assistant_resource_directory(context)
{
  if (context.resource_directory)
  {
    return context.resource_directory;
  }
  context.resource_directory =
    await resolve_world_resource_directory((command, args) => context.run.tool(command, args, 60000));
  return context.resource_directory;
}

function collect_owned_resource_paths(value, paths)
{
  if (typeof value === "string")
  {
    const normalized = value.replaceAll("\\", "/");
    if (normalized.toLowerCase().includes("mcp/blockout/") && path.posix.extname(normalized))
    {
      paths.add(normalized);
    }
    return;
  }
  if (Array.isArray(value))
  {
    for (const item of value)
    {
      collect_owned_resource_paths(item, paths);
    }
    return;
  }
  if (!value || typeof value !== "object")
  {
    return;
  }
  for (const item of Object.values(value))
  {
    collect_owned_resource_paths(item, paths);
  }
}

export function track_owned_resource_paths(context, command, args, result)
{
  if (!context?.focused_asset_run || result?.ok !== true || !resource_writing_commands.has(command))
  {
    return;
  }
  const owned_paths = context.owned_resource_paths ??= new Set();
  collect_owned_resource_paths(args, owned_paths);
  collect_owned_resource_paths(result, owned_paths);
}

export function route_revision_resource_paths(value, candidate_root)
{
  if (typeof value === "string")
  {
    const normalized = value.replaceAll("\\", "/");
    if (normalized === candidate_root || normalized.startsWith(`${candidate_root}/`))
    {
      return normalized;
    }
    const library_root = "cache/mcp/blockout/";
    if (normalized.startsWith(library_root))
    {
      return `${candidate_root}/work/${normalized.slice(library_root.length)}`;
    }
    return value;
  }
  if (Array.isArray(value))
  {
    return value.map((entry) => route_revision_resource_paths(entry, candidate_root));
  }
  if (value && typeof value === "object")
  {
    return Object.fromEntries(
      Object.entries(value).map(([key, entry]) => [key, route_revision_resource_paths(entry, candidate_root)]),
    );
  }
  return value;
}

// the prefab is rewritten as the asset grows, so the file on disk always holds what has been built so far.
// a run that dies at part thirty leaves thirty usable parts instead of nothing, and the asset appears in the
// library while it is being made rather than in one lump at the end
//
// throttled, because a build issues dozens of these in a row and the point is a recent file, not every
// intermediate state. a failure here is not the model's problem and must not surface as a tool error
export async function save_asset_progress(context, command, result)
{
  if (
    context?.focused_asset_run || !context?.authoring_root_id || !context?.authoring_prefab_path ||
    result?.ok !== true ||
    !part_changing_commands.has(command)
  )
  {
    return;
  }

  const now = Date.now();
  if (now - (context.authoring_saved_at ?? 0) < 10000)
  {
    return;
  }
  context.authoring_saved_at = now;

  try
  {
    const result = await context.run.tool(
      "prefab_save",
      { id: context.authoring_root_id, path: context.authoring_prefab_path },
      25000,
    );
    track_owned_resource_paths(context, "prefab_save", { path: context.authoring_prefab_path }, result);
  }
  catch
  {
  }
}

export async function register_assistant_asset(context, command, args, result)
{
  if (context.focused_asset_run && !context.finalizing_asset)
  {
    return result;
  }
  const registration = await auto_register_world_asset(
    get_project_root(),
    await assistant_resource_directory(context),
    command,
    args,
    result,
  );
  if (registration)
  {
    result.asset_registration = registration;
    const asset_id = registration.asset?.id;
    const current_path = registration.asset?.path;
    if (asset_id && current_path)
    {
      context.mesh_doctor_asset_id = asset_id;
      context.mesh_doctor_current = { asset_id, path: current_path };
      context.latest_prefab_path = current_path;
    }
  }
  return result;
}

// collapses the parts that share a material before the prefab is written
//
// the geometry stage is told to split a surface off into its own part whenever it needs its own material
// or its own parameters, which is the only way to author detail, and it leaves a chair sitting at forty
// draw calls. this runs on the way to disk so the saved prefab is cheap and the authoring
// stage never has to think about the cost
//
// the caller decides whether the entity is a single object. collapsing one is the whole point, collapsing
// a scene root would fuse every wooden thing in a room into one entity and lose the scene's structure
export async function make_game_ready(context, entity_id)
{
  if (!entity_id)
  {
    return null;
  }

  const report = await context.run.tool(
    "entity_make_game_ready",
    {
      id: entity_id,
      ...(context.asset_revision?.candidate_path
        ? {
            path: `${
              path.posix.dirname(context.asset_revision.candidate_path)
            }/work/meshes/${
              context.asset_revision.asset_id
            }_merged.mesh`,
          }
        : {}),
    },
    focused_command_timeout(context, 120000),
  );

  // a failure here costs an optimisation, not the asset, so the save carries on either way
  if (!report?.ok)
  {
    context.run.event(
      "stage_note",
      { text: `game ready pass skipped: ${report?.error ?? "the engine did not answer"}` },
    );
    return null;
  }

  if (report.entities_removed > 0)
  {
    context.run.event(
      "stage_note",
      { text: `game ready: ${report.renderers_before} meshes merged down to ${report.renderers_after} by material` },
    );
  }
  track_owned_resource_paths(context, "entity_make_game_ready", { id: entity_id }, report);
  return report;
}
