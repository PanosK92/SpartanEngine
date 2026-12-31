/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// entities, accepting the argument names agents tend to use

import { calibrate_lights, delete_entity_batch, map_batch_items } from "../entities.mjs";
import { bind_generated_mesh } from "../meshes.mjs";

async function add_tag({ run, args })
{
  return run.tool("entity_update", { id: args.id, tags: [args.tag], tags_mode: "merge" });
}

async function replace_tags({ run, args })
{
  return run.tool("entity_update", { id: args.id, tags: args.tags ?? [], tags_mode: "replace" });
}

// an answer ends the command, undefined hands it on to the engine as it is
export const entity_commands = {
  async entity_delete_batch({ run, args })
  {
    return delete_entity_batch(run, args);
  },

  entity_tag_add: add_tag,

  entity_add_tag: add_tag,

  entity_tags_set: replace_tags,

  entity_set_tags: replace_tags,

  semantic_tag_set: replace_tags,

  async entity_create_primitive_batch({ run, command, args })
  {
    const items = Array.isArray(args.items) ? args.items : [];
    if (items.length === 0)
    {
      return {
        ok: true,
        introspection: true,
        required: ["items"],
        note: "items must contain one to 64 primitive descriptions",
      };
    }
    return run.tool(command, map_batch_items(items, { parent_id: args.parent_id }), 60000);
  },

  async entity_create_light_batch({ run, command, args })
  {
    const items = Array.isArray(args.items) ? args.items : [];
    if (items.length === 0)
    {
      return {
        ok: true,
        introspection: true,
        required: ["items"],
        note: "items must contain one to 64 light descriptions",
      };
    }
    return run.tool(command, map_batch_items(items, { parent_id: args.parent_id }, "light_type"), 60000);
  },

  async entity_create_primitive({ run, command, args })
  {
    if (args.primitive_type === "mesh" || args.type === "mesh" && args.mesh)
    {
      const created = await run.tool("entity_create_empty", { name: args.name, parent_id: args.parent_id });
      if (!created.ok)
      {
        return created;
      }
      if (args.position || args.rotation_euler || args.scale)
      {
        await run.tool(
          "entity_set_transform",
          { id: created.entity.id, position: args.position, rotation_euler: args.rotation_euler, scale: args.scale },
        );
      }
      const bind_args = { ...args, id: created.entity.id };
      const collision_requested = args.with_physics === true || args.collision === true || Boolean(args.body_type);
      return collision_requested
        ? bind_generated_mesh(run, bind_args)
        : run.tool("render_set_mesh", { id: created.entity.id, mesh: args.mesh, material: args.material });
    }
    return run.tool(
      command,
      {
        ...args,
        primitive_type: args.primitive_type ?? args.type,
        with_physics: args.with_physics ?? (args.collision === undefined ? undefined : args.collision !== false),
      },
      60000,
    );
  },

  async entity_set_transform_batch({ run, command, args })
  {
    const items = args.items ?? args.entities ?? args.transforms;
    if (!Array.isArray(items))
    {
      return run.tool(command, args, 60000);
    }
    if (items.length < 1 || items.length > 64)
    {
      return { ok: false, error: "entity_set_transform_batch requires one to 64 items" };
    }
    const mapped = { count: items.length };
    for (let index = 0; index < items.length; index++)
    {
      const item = items[index] ?? {};
      const rotation = item.rotation;
      mapped[`item_${index}_id`] = item.id ?? item.entity_id;
      mapped[`item_${index}_position`] = item.position ?? item.position_local;
      mapped[`item_${index}_rotation_euler`] =
        item.rotation_euler ?? item.rotation_local ??
        (
          Array.isArray(rotation) && rotation.length === 3 ? rotation : undefined
        );
      mapped[`item_${index}_rotation`] = Array.isArray(rotation) && rotation.length === 4 ? rotation : undefined;
      mapped[`item_${index}_scale`] = item.scale ?? item.scale_local;
    }
    return run.tool(command, mapped, 60000);
  },

  async entity_set_transform({ run, command, args })
  {
    const rotation = args.rotation;
    return run.tool(
      command,
      {
        ...args,
        id: args.id ?? args.entity_id,
        position: args.position ?? args.position_local,
        rotation_euler:
          args.rotation_euler ?? args.rotation_local ??
          (
            Array.isArray(rotation) && rotation.length === 3 ? rotation : undefined
          ),
        rotation: Array.isArray(rotation) && rotation.length === 4 ? rotation : undefined,
        scale: args.scale ?? args.scale_local,
      },
      60000,
    );
  },

  async entity_select({ run, command, args })
  {
    return run.tool(command, { ...args, id: args.id ?? args.entity_id }, 60000);
  },

  async lights_calibrate({ run, args })
  {
    return calibrate_lights(run, args);
  },
};
