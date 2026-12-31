/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the names and arguments agents reach for, turned into the ones that exist

import { normalize_mesh_arguments } from "../meshes.mjs";

const aliases = {
  prefab_create: "prefab_save",
  entity_describe: "entity_get",
  entity_inspect: "entity_get",
  entity_children: "entity_list_children",
  entity_get_children: "entity_list_children",
  advice_to_maintainers_report: "advice_to_maintainers_append",
  advice_to_maintainers_add: "advice_to_maintainers_append",
  advice_to_maintainers_note: "advice_to_maintainers_append",
  engine_command: "spartan_engine_command",
};

function use_entity_id(request)
{
  if (request.args.entity_id && !request.args.id)
  {
    request.args.id = request.args.entity_id;
  }
}

function use_component_as_type(request)
{
  if (request.args.component && !request.args.type)
  {
    request.args.type = request.args.component;
  }
}

function use_material_file(request)
{
  if (typeof request.args.path === "string" && request.args.path.endsWith(".material"))
  {
    request.args.path = `${request.args.path.slice(0, -9)}.xml`;
  }
}

// each may correct the request in place, one that returns something has refused it
const corrections = {
  // reads one material or lists resources, depending on what was passed
  resource_read(request)
  {
    const has_name = typeof request.args.name === "string" && request.args.name.trim().length > 0;
    const has_path = typeof request.args.path === "string" && request.args.path.trim().length > 0;
    const has_list_query =
      request.args.type !== undefined || request.args.limit !== undefined || request.args.offset !== undefined;
    const unsupported_fields = Object.keys(request.args).filter(
      (key) => !["name", "path", "type", "limit", "offset"].includes(key),
    );
    if (unsupported_fields.length > 0)
    {
      return {
        ok: false,
        error: `resource_read does not accept ${unsupported_fields.join(", ")}`,
        code: "invalid_arguments",
      };
    }
    if ((has_name && has_path) || ((has_name || has_path) && has_list_query))
    {
      return {
        ok: false,
        error:
          "resource_read is ambiguous, pass exactly one material name or path for material_get, or pass only type, limit, and offset for resource_list",
        code: "invalid_arguments",
      };
    }
    if (has_name || has_path)
    {
      request.command = "material_get";
      request.args = has_name ? { name: request.args.name } : { path: request.args.path };
    }
    else
    {
      request.command = "resource_list";
      request.args = { type: request.args.type, limit: request.args.limit, offset: request.args.offset };
    }
  },

  prefab_save(request)
  {
    if (request.context.focused_asset_run && !request.context.finalizing_asset)
    {
      return { ok: false, deferred: true, error: "focused asset prefab save runs once during finalization" };
    }
    use_entity_id(request);
  },

  compound_create(request)
  {
    if (request.context.focused_asset_run && !request.context.finalizing_asset && request.args.prefab_path)
    {
      request.args = { ...request.args, prefab_path: undefined };
    }
  },

  mesh_generate(request)
  {
    request.args = normalize_mesh_arguments(request.args);
  },

  mesh_generate_batch(request)
  {
    if (Array.isArray(request.args.items))
    {
      request.args = { ...request.args, items: request.args.items.map(normalize_mesh_arguments) };
    }
  },

  entity_find(request)
  {
    if (request.args.query && !request.args.name && !request.args.tag)
    {
      request.args.name = request.args.query;
    }
  },

  component_set_batch(request)
  {
    if (request.args.body_type === "static")
    {
      request.args = { ...request.args, body_type: undefined, static: true };
    }
  },

  mesh_doctor_select(request)
  {
    if (request.args.asset && !request.args.asset_id)
    {
      request.args.asset_id = request.args.asset;
    }
  },

  entity_render_materials: use_entity_id,
  entity_get: use_entity_id,
  entity_delete: use_entity_id,
  mesh_doctor_preview_entity: use_entity_id,
  component_set: use_component_as_type,
  entity_add_component: use_component_as_type,
  entity_remove_component: use_component_as_type,
  material_get: use_material_file,
  material_set_property: use_material_file,
  material_set_texture: use_material_file,
};

export function resolve_command(request)
{
  if (request.args.arguments && typeof request.args.arguments === "object" && !Array.isArray(request.args.arguments))
    {
      request.args = { ...request.args, ...request.args.arguments };
      delete request.args.arguments;
    }
  request.command = aliases[request.command] ?? request.command;
  const refusal = corrections[request.command]?.(request);
  // resource_read turns into another command, which has corrections of its own
  return refusal ?? (request.command === "material_get" ? use_material_file(request) : undefined);
}
