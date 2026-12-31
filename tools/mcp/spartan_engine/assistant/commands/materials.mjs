/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// materials, textures and the resources registered as they are made

import { create_material_palette, create_textured_material, set_material_properties } from "../materials.mjs";
import { register_assistant_asset } from "../resources.mjs";

async function create_textured({ run, args })
{
  return create_textured_material(run, args);
}

async function set_properties({ run, args })
{
  return set_material_properties(run, args.path ?? args.name, args.properties ?? args);
}

async function create_registered_resource({ context, run, command, args })
{
  const revision = context.asset_revision?.asset_id ? context.asset_revision : null;
  if (revision)
  {
    args = { ...args, skip_catalog_registration: true, library_asset: false, catalog_register: false };
    if (command === "prefab_save")
    {
      args.name = revision.asset_name;
      args.path = `cache/mcp/blockout/prefabs/${revision.asset_id}.prefab`;
    }
  }
  const result = await run.tool(command, args, 60000);
  if (revision && command === "prefab_save" && result.ok)
  {
    context.asset_revision_path = result.path ?? args.path;
  }
  return register_assistant_asset(context, command, args, result);
}

// an answer ends the command, undefined hands it on to the engine as it is
export const material_commands = {
  async material_palette_create({ run, args })
  {
    return create_material_palette(run, args);
  },

  material_textured_create: create_textured,

  textured_material_create: create_textured,

  async texture_generate({ args })
  {
    if (!Array.isArray(args.layers))
    {
      return {
        ok: true,
        introspection: true,
        required: ["name", "layers"],
        note:
          "layers is an array of objects, each with a type of fill, linear_gradient, radial_gradient, noise, checker, stripes, bricks, tiles, spots, scratches, shape or text",
      };
    }
  },

  material_set: set_properties,

  material_update: set_properties,

  material_configure: set_properties,

  material_set_properties: set_properties,

  material_create: create_registered_resource,

  material_semantic_create: create_registered_resource,

  prefab_save: create_registered_resource,
};
