/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the shared asset library, its assets, its materials and pending revisions

import { world_asset_candidate_apply, world_asset_candidate_discard, world_asset_candidate_status, world_asset_fork, world_asset_inspect, world_asset_load, world_asset_register, world_asset_search, world_material_fork, world_material_inspect, world_material_publish } from "../../world_asset_catalog.mjs";

async function handle_revision({ context, run, command, args, catalog_root, catalog_directory })
{
  if (
    context.asset_revision?.asset_id &&
    (
      command === "world_asset_revision_apply" || command === "world_asset_revision_discard"
    )
  )
  {
    return {
      ok: false,
      deferred: true,
      error: "finish the revision run before the user can apply or discard its candidate",
    };
  }
  let asset_id = args.asset_id ?? args.id ?? context.asset_revision?.asset_id ?? context.mesh_doctor_asset_id;
  if (!asset_id)
  {
    const viewer_status = await run.tool("mesh_doctor_status", {}, 10000);
    asset_id = viewer_status.selected_asset_id;
  }
  if (!asset_id)
  {
    return { ok: false, error: "select an asset or pass asset_id" };
  }
  const candidate_args = { ...args, asset_id };
  if (command === "world_asset_revision_status")
  {
    return world_asset_candidate_status(catalog_root, catalog_directory, candidate_args);
  }
  if (command === "world_asset_revision_apply")
  {
    const applied = await world_asset_candidate_apply(catalog_root, catalog_directory, candidate_args);
    if (applied.ok)
    {
      applied.mesh_doctor = await run.tool("mesh_doctor_select", { asset_id }, 10000);
    }
    return applied;
  }
  if (command === "world_asset_revision_discard")
  {
    const discarded = await world_asset_candidate_discard(catalog_root, catalog_directory, candidate_args);
    if (discarded.ok)
    {
      discarded.mesh_doctor = await run.tool("mesh_doctor_select", { asset_id }, 10000);
    }
    return discarded;
  }
  const status = await world_asset_candidate_status(catalog_root, catalog_directory, candidate_args);
  if (!status.ok || !status.candidate_active)
  {
    return { ...status, ok: false, error: status.error ?? "asset has no pending revision candidate" };
  }
  const candidate_type = status.candidate?.candidate_catalog_asset?.type;
  if (candidate_type === "material" || candidate_type === "texture")
  {
    const preview = await run.tool("mesh_doctor_select", { path: status.candidate_path }, 10000);
    return { ...status, ok: preview.ok, preview };
  }
  const created = await run.tool(
    "entity_create_empty",
    { name: `${asset_id}_candidate_preview`, active: false, transient: true, tags: ["revision_candidate_preview"] },
    10000,
  );
  if (!created.ok)
  {
    return created;
  }
  const loaded = candidate_type === "mesh"
    ? await run.tool("render_set_mesh", { id: created.entity.id, mesh: status.candidate_path }, 20000)
    : await run.tool(
        "prefab_load",
        { path: status.candidate_path, parent_id: created.entity.id, name: `${asset_id}_candidate_preview` },
        30000,
      );
  if (!loaded.ok)
  {
    return loaded;
  }
  const preview = await run.tool("mesh_doctor_preview_entity", { id: created.entity.id }, 10000);
  return { ...status, ok: preview.ok, preview, preview_entity_id: created.entity.id };
}

// an answer ends the command, undefined hands it on to the engine as it is
export const library_commands = {
  world_asset_revision_status: handle_revision,

  world_asset_revision_preview: handle_revision,

  world_asset_revision_apply: handle_revision,

  world_asset_revision_discard: handle_revision,

  async world_asset_search({ args, catalog_root, catalog_directory })
  {
    return world_asset_search(catalog_root, catalog_directory, args);
  },

  async world_asset_inspect({ args, catalog_root, catalog_directory })
  {
    return world_asset_inspect(catalog_root, catalog_directory, args);
  },

  async world_asset_register({ context, run, args, catalog_root, catalog_directory })
  {
    if (context.focused_asset_run && !context.finalizing_asset)
    {
      return { ok: false, deferred: true, error: "focused asset registration runs once after final save" };
    }
    const revision = context.asset_revision?.asset_id ? context.asset_revision : null;
    if (revision)
    {
      args = {
        ...args,
        type: revision.asset_type,
        asset_id: revision.asset_id,
        name: revision.asset_name,
        path: context.asset_revision_path ?? args.path,
      };
    }
    const result = await world_asset_register(catalog_root, catalog_directory, args);
    if (result.ok && (args.type === "mesh" || args.type === "prefab") && context.focused_asset_run)
    {
      const asset_id = result.asset?.id ?? args.asset_id;
      const current_path = result.asset?.path;
      const selection = await run.tool("mesh_doctor_select", { asset_id }, 10000);
      if (selection.ok)
      {
        context.mesh_doctor_asset_id = asset_id;
        context.mesh_doctor_current = { asset_id, path: current_path };
        context.latest_prefab_path = current_path;
      }
      result.mesh_doctor = selection;
    }
    return result;
  },

  async world_asset_fork({ args, catalog_root, catalog_directory })
  {
    return world_asset_fork(catalog_root, catalog_directory, args);
  },

  async world_material_fork({ args, catalog_root, catalog_directory, catalog_send })
  {
    return world_material_fork(catalog_root, catalog_directory, args, catalog_send);
  },

  async world_asset_load({ args, catalog_root, catalog_directory, catalog_send })
  {
    return world_asset_load(catalog_root, catalog_directory, args, catalog_send);
  },

  async world_material_inspect({ args, catalog_root, catalog_directory, catalog_send })
  {
    return world_material_inspect(catalog_root, catalog_directory, args, catalog_send);
  },

  async world_material_publish({ args, catalog_root, catalog_directory, catalog_send })
  {
    return world_material_publish(catalog_root, catalog_directory, args, catalog_send);
  },
};
