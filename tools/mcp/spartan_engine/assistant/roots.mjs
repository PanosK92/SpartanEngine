/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// finding or creating the entity a run builds under

import { scene_root_name_from_prompt } from "../intent_router.mjs";
import { is_engine_bridge_failure } from "./limits.mjs";

function quality_root_from_matches(matches)
{
  const match_ids = new Set(matches.map((match) => String(match.id)));
  const hierarchy_roots = matches.filter(
    (match) => !match.parent_id || String(match.parent_id) === "0" || !match_ids.has(String(match.parent_id)),
  );
  return (
    hierarchy_roots.find((match) =>
      Array.isArray(match.tags) && match.tags.some((tag) => String(tag).startsWith("semantic_id=")),
    ) ??
    hierarchy_roots[0] ??
    matches[0]
  );
}

export async function resolve_quality_root(run, target_name, attempts = 10, options = {})
{
  let last_result = { ok: false, error: "quality root not found" };
  for (let attempt = 0; attempt < attempts; attempt++)
  {
    const exact = await run.tool("entity_find", { name: target_name, match: "exact", limit: 100 });
    const exact_root = quality_root_from_matches(exact.matches ?? []);
    last_result = exact;
    if (is_engine_bridge_failure(exact))
    {
      return { ...exact, root: null };
    }
    if (exact.ok && exact_root)
    {
      return { ...exact, root: exact_root, resolution: "exact_name" };
    }
    if (attempt < attempts - 1)
    {
      await new Promise((resolve) => setTimeout(resolve, 500));
    }
  }

  if (options.exact_only)
  {
    return { ...last_result, root: null };
  }

  const partial = await run.tool("entity_find", { name: target_name, match: "contains", limit: 100 });
  const partial_root = quality_root_from_matches(partial.matches ?? []);
  if (partial.ok && partial_root)
  {
    return { ...partial, root: partial_root, resolution: "partial_name" };
  }
  return { ...last_result, root: null };
}

export async function resolve_selected_quality_root(run)
{
  const selection = await run.tool("selection_get", {});
  const selected_id = selection.selected_ids?.[0];
  if (!selection.ok || !selected_id)
  {
    return { ok: false, root: null, error: "quality root selection is empty" };
  }

  const entity = await run.tool("entity_get", { id: selected_id });
  if (!entity.ok || !entity.entity)
  {
    return { ...entity, root: null };
  }

  return { ...entity, root: entity.entity, resolution: "selection" };
}

export function scene_plan_root_name(root, fallback)
{
  return String(root?.name ?? fallback ?? "selected_scene");
}

export function recover_new_build_intent(prompt, intent, run)
{
  const value = String(prompt ?? "").toLowerCase().trim();
  const starts_new_build =
    /^(?:create|make|build|generate|construct|block\s*out|grey\s*box|gray\s*box|design)\b/.test(value);
  const explicitly_existing =
    /\b(?:existing|selected|current|this)\s+(?:scene|environment|entity|area|level|map)\b/.test(value);
  if (
    intent?.kind !== "scene_rebuild" || !starts_new_build || explicitly_existing ||
    (intent.target_name && !intent.use_selected)
  )
  {
    return intent;
  }

  const target_name = scene_root_name_from_prompt(prompt);
  const recovered = { ...intent, target_name, use_selected: false };
  run.receipt("build target corrected", {
    previous_target_name: intent.target_name ?? "",
    previous_use_selected: Boolean(intent.use_selected),
    target_name,
  });
  return recovered;
}

export function asset_file_name(value)
{
  const safe = String(value ?? "asset").toLowerCase().replace(/[^a-z0-9_-]+/g, "_").replace(/^_+|_+$/g, "");
  return safe || "asset";
}

async function ensure_edit_mode(run, snapshot)
{
  const playing = snapshot?.status?.playing === true || snapshot?.playing === true;
  if (!playing)
  {
    return;
  }
  await run.tool("engine_set_mode", { mode: "edit" }, 15000);
}

export async function prepare_focused_asset_root(run, snapshot, target_name)
{
  const prefab_path = `${asset_file_name(target_name)}.prefab`;

  await ensure_edit_mode(run, snapshot);

  const created = await run.tool(
    "entity_create_empty",
    {
      name: target_name,
      position: [0, 0, 0],
      active: false,
      transient: true,
      tags: ["authoring_workspace", "mcp_generated"],
    },
    10000,
  );
  if (!created.ok)
  {
    return null;
  }

  await run.tool("mesh_doctor_preview_entity", { id: created.entity.id }, 10000);
  return { ...created.entity, prefab_path, prefab_ready: false };
}
