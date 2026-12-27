/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// what is looked up before the agent starts, the library, the plan, the asset to revise and the reference images

import fs from "node:fs/promises";
import path from "node:path";
import { build_reuse_plan, inventory_from_brief, inventory_from_plan, resolve_asset_by_name } from "../asset_reuse.mjs";
import { create_design_brief, suggest_scene_plan } from "../design_intelligence.mjs";
import { is_scene_stage_request } from "../intent_router.mjs";
import { get_project_root, resolve_readable_path } from "../shared_codebase.mjs";
import { world_asset_candidate_create, world_asset_search } from "../world_asset_catalog.mjs";
import { assistant_resource_directory } from "./resources.mjs";

// asks the library, once, for every object this scene is going to need. the agent was already told in
// prose to search before building and reliably did not, partly because it only ever learns it needs a
// table halfway through, so the asking happens here where the inventory is already known
export async function prepare_asset_reuse_plan(context, run, brief, prepared_plan)
{
  const items = [...inventory_from_brief(brief), ...inventory_from_plan(prepared_plan?.plan)];
  if (items.length === 0)
  {
    return null;
  }

  const plan = await build_reuse_plan({
    project_root: get_project_root(),
    resource_directory: await assistant_resource_directory(context),
    items,
  });

  run.receipt("asset library checked", {
    wanted: items.length,
    reusable: plan.reuse.length,
    to_build: plan.missing.length,
    library_size: plan.library_size,
    reuse: plan.reuse.map((entry) => ({ wanted: entry.wanted, asset_id: entry.asset?.asset_id })),
  });
  return plan;
}

export async function prepare_asset_library_context(context, prompt, prepared_plan)
{
  const elements = prepared_plan?.plan?.elements ?? [];
  const requests = [
    { query: prompt, tags: [] },
    ...elements.slice(0, 12).map((element) => ({
      query: element.name ?? element.role ?? element.purpose ?? "",
      tags: element.semantic_tags ?? [],
    })),
  ].filter((request) => request.query);
  const resource_directory = await assistant_resource_directory(context);
  const matches = [];
  const seen = new Set();
  for (const request of requests)
  {
    const result = await world_asset_search(get_project_root(), resource_directory, { ...request, limit: 3 });
    for (const asset of result.matches ?? [])
    {
      if (!asset.path || seen.has(asset.id))
      {
        continue;
      }
      seen.add(asset.id);
      matches.push(asset);
    }
  }
  return matches.slice(0, 20);
}

// puts the asset the user named in front of the agent, already loaded, so the run continues the asset
// instead of designing a replacement for it
//
// the router only recognised the shape of the request, so this is where the claim is tested. if the named
// asset is not in the library the answer is null and the run carries on as an ordinary build, which is the
// right outcome, a request to revise something that does not exist is a request to create it
export async function prepare_asset_revision({ context, intent, run })
{
  let asset_hint = intent?.asset_hint ?? "";
  if (!asset_hint && intent?.use_selected)
  {
    const status = await run.tool("mesh_doctor_status", {}, 10000);
    asset_hint = status.ok ? status.selected_asset_id ?? "" : "";
  }

  const resolved = await resolve_asset_by_name({
    project_root: get_project_root(),
    resource_directory: await assistant_resource_directory(context),
    hint: asset_hint,
  });
  if (!resolved.ok)
  {
    run.receipt("asset revision declined", {
      hint: asset_hint,
      reason: resolved.reason,
      ambiguous: resolved.ambiguous ?? [],
    });

    // several assets answer the name equally well. loading one of them would edit the wrong asset and
    // loading none of them would quietly build a duplicate of something the library already has, so the
    // choice goes to the agent, which can read the request and inspect the matches
    if ((resolved.ambiguous ?? []).length > 0)
    {
      return {
        ambiguous: resolved.ambiguous,
        hint: asset_hint,
        aspects: intent?.revision_aspects ?? [],
        root_id: null,
      };
    }
    return null;
  }

  const asset = resolved.asset;
  if (asset.type !== "prefab" && asset.type !== "mesh")
  {
    return {
      root_id: null,
      asset_id: asset.id,
      candidate_error:
        "automatic revisions require a prefab or mesh asset, revise standalone materials and textures through their owning prefab",
    };
  }
  const resource_directory = await assistant_resource_directory(context);
  const candidate =
    await world_asset_candidate_create(
      get_project_root(),
      resource_directory,
      { asset_id: asset.id, candidate_path: asset.path },
    );
  if (!candidate.ok)
  {
    run.receipt("asset revision declined", {
      asset_id: asset.id,
      reason: candidate.error ?? "could not create a copy-on-write candidate",
      pending_candidate: candidate.candidate_active === true,
      generation: candidate.generation ?? null,
    });
    return {
      root_id: null,
      asset_id: asset.id,
      candidate_error: candidate.error ?? "could not create a copy-on-write candidate",
      candidate_generation: candidate.generation ?? null,
    };
  }
  const created = await run.tool(
    "entity_create_empty",
    {
      name: asset.name || asset.id,
      position: [0, 0, 0],
      active: false,
      transient: true,
      tags: ["authoring_workspace", "revision_candidate", "mcp_generated"],
    },
    10000,
  );
  let root = created.ok && created.entity?.id ? created.entity : null;
  if (root && asset.type === "prefab")
  {
    const loaded = await run.tool(
      "prefab_load",
      { path: candidate.candidate_path, parent_id: root.id, name: asset.name || asset.id },
      30000,
    );
    if (!loaded.ok)
    {
      root = null;
    }
  }
  else if (root && asset.type === "mesh")
  {
    const assigned = await run.tool("render_set_mesh", { id: root.id, mesh: candidate.candidate_path }, 20000);
    if (!assigned.ok)
    {
      root = null;
    }
  }
  const source = `candidate copy of ${asset.path}`;

  if (!root?.id)
  {
    run.receipt("asset revision declined", {
      asset_id: asset.id,
      reason: "the candidate loaded but produced no entity to edit",
    });
    return null;
  }

  // work happens off the main viewport, the same isolation a focused build gets
  await run.tool("entity_update", { id: root.id, active: false, transient: true }, 10000);
  await run.tool("mesh_doctor_open", {}, 10000);
  await run.tool("mesh_doctor_preview_entity", { id: root.id }, 10000);

  // the parts and their materials are what the change has to be aimed at, handing them over saves the
  // agent from rediscovering the asset before it can touch it, which is where the redesign creeps in
  const parts = await run.tool("entity_render_materials", { id: root.id }, 20000);

  const revision = {
    asset_id: asset.id,
    asset_name: asset.name || asset.id,
    asset_type: asset.type,
    aliases: asset.aliases ?? [],
    tags: asset.tags ?? [],
    constraints: asset.constraints ?? {},
    candidate_path: candidate.candidate_path,
    candidate_generation: candidate.generation,
    candidate_manifest_path: candidate.manifest_path,
    root_id: root.id,
    root_name: root.name ?? asset.name ?? asset.id,
    source,
    aspects: intent?.revision_aspects ?? [],
    parts: parts.ok ? (parts.materials ?? []) : [],
    matched_on: resolved.matched_on ?? [],
    alternatives: resolved.alternatives ?? [],
  };

  run.receipt("asset revision prepared", {
    asset_id: revision.asset_id,
    asset_type: revision.asset_type,
    root_id: revision.root_id,
    source: revision.source,
    candidate_path: revision.candidate_path,
    candidate_generation: revision.candidate_generation,
    aspects: revision.aspects,
    part_count: Array.isArray(revision.parts) ? revision.parts.length : 0,
  });
  return revision;
}

export async function prepare_scene_build_plan({ prompt, intent, run })
{
  if (intent?.kind === "focused_asset" || intent?.kind === "asset_revise")
  {
    return null;
  }
  if (intent?.greybox || is_scene_stage_request(prompt))
  {
    return null;
  }
  const is_scene_construction = intent?.kind === "scene_rebuild" || intent?.kind === "city_develop";
  if (!is_scene_construction || !intent?.target_name)
  {
    return null;
  }

  const brief = create_design_brief(prompt, { root_name: intent.target_name });
  const suggested = suggest_scene_plan(brief);
  if (suggested.ok === false)
  {
    run.receipt("scene design warning", { root_name: intent.target_name, errors: suggested.errors ?? [] });
    return null;
  }

  run.receipt("scene design ready", {
    root_name: intent.target_name,
    source: "generated",
    zone_count: suggested.zones?.length ?? 0,
    element_count: suggested.elements?.length ?? 0,
  });
  return { ok: true, pass: true, plan: suggested };
}

const REFERENCE_IMAGE_MIME = {
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".gif": "image/gif",
  ".webp": "image/webp",
};

const MAX_REFERENCE_IMAGES = 5;

const MAX_REFERENCE_IMAGE_BYTES = 15 * 1024 * 1024;

export async function load_reference_images(paths)
{
  const images = [];
  const loaded = [];
  const skipped = [];
  const seen = new Set();
  for (const raw of Array.isArray(paths) ? paths : [])
  {
    const file_path = String(raw ?? "").trim();
    if (!file_path)
    {
      continue;
    }
    const key = file_path.toLowerCase();
    if (seen.has(key))
    {
      continue;
    }
    seen.add(key);
    if (images.length >= MAX_REFERENCE_IMAGES)
    {
      skipped.push({ path: file_path, reason: "more than 5 images" });
      continue;
    }
    const mime = REFERENCE_IMAGE_MIME[path.extname(file_path).toLowerCase()];
    if (!mime)
    {
      skipped.push({ path: file_path, reason: "use png, jpg, jpeg, gif, or webp" });
      continue;
    }
    try
    {
      const resolved = await resolve_readable_path(file_path);
      const buffer = await fs.readFile(resolved);
      if (buffer.length > MAX_REFERENCE_IMAGE_BYTES)
      {
        skipped.push({ path: file_path, reason: "larger than 15 mb" });
        continue;
      }
      images.push({ data: buffer.toString("base64"), mimeType: mime });
      loaded.push(resolved);
    }
    catch (error)
    {
      skipped.push({ path: file_path, reason: error.message });
    }
  }
  return { images, loaded, skipped };
}
