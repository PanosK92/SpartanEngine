/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { send_engine_command } from "../core/engine_session.mjs";
import { destructive_tool, edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";
import { component_type, entity_identity_args, quaternion, transform_space, vector2, vector3 } from "./shapes.mjs";

const mesh_type = z.enum(["cube", "quad", "plane", "sphere", "cylinder", "cone"]);
const body_type = z.enum(["box", "sphere", "plane", "capsule", "mesh", "mesh_convex", "controller", "vehicle", "cloth"]);

const transform_set_args = {
  id: z.string(),
  position: vector3.optional(),
  rotation: quaternion.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  space: transform_space,
};
const primitive_create_args = {
  mesh: mesh_type.optional(),
  name: z.string().optional(),
  parent_id: z.string().optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  material: z.string().optional().describe("cached material name, cached path, material file path, or default"),
  with_physics: z.boolean().optional().describe("defaults to true, set false only for intentionally non-colliding visual geometry"),
  body_type: body_type.optional(),
  physics_static: z.boolean().optional(),
  physics_kinematic: z.boolean().optional(),
  physics_mass: z.number().optional(),
  physics_friction: z.number().optional(),
  physics_restitution: z.number().optional(),
  ...entity_identity_args,
};

register_tool(
  "entity_snap",
  "Snap an entity hierarchy against static floor, ceiling, wall, or arbitrary surface geometry using its rendered bounds. Surface and wall modes can align orientation to the hit normal.",
  {
    id: z.string(),
    mode: z.enum(["floor", "ceiling", "wall", "surface"]),
    target: vector3.optional(),
    origin: vector3.optional(),
    direction: vector3.optional(),
    offset: z.number().optional(),
    align_to_surface: z.boolean().optional(),
    max_distance: z.number().positive().max(10000).optional(),
  },
  "entity_snap",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.entity_snap,
  },
);

register_tool(
  "entity_spatial_snapshot",
  "Return generic spatial evidence for an entity hierarchy: world render bounds, subtree bounds, components, tags, and downward support gaps. Use this to validate scale, grounding, relationships, and layout without domain-specific assumptions.",
  {
    id: z.string(),
    include_descendants: z.boolean().optional(),
    limit: z.number().int().min(1).max(5000).optional(),
    offset: z.number().int().min(0).max(100000).optional(),
  },
  "entity_spatial_snapshot",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity_spatial_snapshot,
  },
);

register_tool(
  "entity_list",
  "List entities (id, name, parent_id, component names) without transforms. Paginated; prefer entity_find to resolve a named entity.",
  {
    limit: z.number().int().min(1).max(1000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "entity_list",
  { annotations: read_only, outputSchema: output_schemas.entity_list },
);

register_tool(
  "entity_find",
  "Find entities by name and/or tag without listing the whole scene. Tags mark roles, e.g. car parts carry wheel, wheel_front, wheel_left tags.",
  {
    name: z.string().optional(),
    tag: z.string().optional(),
    match: z.enum(["exact", "contains"]).optional(),
    limit: z.number().int().min(1).max(100).optional(),
  },
  "entity_find",
  { annotations: read_only, outputSchema: output_schemas.entity_find },
);

register_tool(
  "entity_find_by_component",
  "Find entities that have a specific component type.",
  {
    type: z.string().optional(),
    component_type: z.string().optional(),
    limit: z.number().int().min(1).max(1000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "entity_find_by_component",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity_list,
    map_args: (args) =>
    {
      const raw = args.type ?? args.component_type;
      if (raw === undefined)
      {
        throw new Error("missing type");
      }
      const type = String(raw).toLowerCase();
      if (!component_type.options.includes(type))
      {
        throw new Error(`unknown component type '${raw}', expected one of ${component_type.options.join(", ")}`);
      }
      return { type, limit: args.limit, offset: args.offset };
    },
  },
);

register_tool(
  "entity_resolve",
  "Resolve one entity by id, name, or current selection and return a compact entity receipt.",
  {
    id: z.string().optional(),
    name: z.string().optional(),
    selected: z.boolean().optional(),
  },
  "entity_resolve",
  { annotations: read_only, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_get",
  "Read a single entity by id or name.",
  {
    id: z.string().optional(),
    entity: z.string().optional(),
    name: z.string().optional(),
  },
  "entity_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity,
    map_args: (args) =>
    {
      const id = args.id ?? args.entity ?? args.name;
      if (id === undefined)
      {
        throw new Error("missing id");
      }
      return { id: String(id) };
    },
  },
);

register_tool("selection_get", "Read the selected entity ids.", {}, "selection_get", {
  annotations: read_only,
  outputSchema: output_schemas.selection_get,
});

register_tool(
  "selection_update",
  "Update editor selection: clear, set/add/remove/toggle one entity, or set selection by component type.",
  {
    action: z.enum(["clear", "set", "add", "remove", "toggle", "set_by_component"]),
    id: z.string().optional(),
    type: component_type.optional(),
  },
  "selection_update",
  { annotations: edit_tool, outputSchema: output_schemas.selection_get },
);

register_tool("primitive_types", "List valid Spartan built-in primitive mesh names and aliases.", {}, "primitive_types", {
  annotations: read_only,
  outputSchema: output_schemas.primitive_types,
});

register_tool(
  "entity_create_water",
  [
    "Create water: a fountain basin, a pool, a flooded room, a pond or the open sea. This is the only way to make water, a plane or mesh with a blue or glass material is never water.",
    "The surface has FFT waves, wakes and foam from whatever moves through it, refraction, caustics and depth. Things float in it and the player swims in it.",
    "Give size for bounded water. The position is the middle of the surface, not of the bed. Leave size out for the endless sea, a world has one sea at most.",
    "Make the basin and its bed yourself, the surface should reach slightly into the walls. Aim WaterJet particle emitters at it for a fountain, they make rings where they land.",
  ].join(" "),
  {
    name: z.string().optional(),
    parent_id: z.string().optional(),
    position: vector3.optional().describe("middle of the surface, in the space of the parent"),
    yaw_degrees: z.number().optional(),
    size: vector2.optional().describe("metres along x and z, leave out for the sea"),
    round: z.boolean().optional().describe("an ellipse instead of a rectangle"),
    depth: z.number().positive().optional().describe("metres from the surface to the bed"),
    tint: vector3.optional().describe("linear color, 0 to 1"),
    wave_size: z.number().min(0).optional().describe("about 0.2 to 0.45 indoors, leave out for the default"),
    clarity: z.number().min(0).max(1).optional(),
    ...entity_identity_args,
  },
  "entity_create_water",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_create_empty",
  "Create an empty entity in edit mode.",
  {
    name: z.string().optional(),
    parent_id: z.string().optional(),
    position: vector3.optional(),
    rotation_euler: vector3.optional(),
    scale: vector3.optional(),
    active: z.boolean().optional(),
    transient: z.boolean().optional(),
    ...entity_identity_args,
  },
  "entity_create_empty",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_create_primitive",
  "Create a primitive render entity in edit mode with static matching collision by default, plus optional transform, parent, material, and physics overrides.",
  primitive_create_args,
  "entity_create_primitive",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_local_tool(
  "entity_create_primitive_batch",
  {
    title: "entity create primitive batch",
    description: "Create many primitive render entities with static matching collision by default. Preferred for blockouts, rooms, props, and repeated geometry; keep count under 64.",
    inputSchema: {
      items: z.array(z.object(primitive_create_args)).min(1).max(64),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) =>
  {
    const args = { count: items.length };
    const keys = Object.keys(primitive_create_args);
    for (let i = 0; i < items.length; i++)
    {
      for (const key of keys)
      {
        if (items[i][key] !== undefined && items[i][key] !== null)
        {
          args[`item_${i}_${key}`] = items[i][key];
        }
      }
    }

    const result = await send_engine_command("entity_create_primitive_batch", args);
    return tool_result({
      ...result,
      created_count: result.created_count ?? result.created?.length ?? 0,
    });
  },
);

register_tool(
  "entity_update",
  "Rename, activate, deactivate, reparent, or retag an entity in edit mode. Use parent_id root to detach. tags_mode defaults to replace; use merge to preserve semantic identity. prefab_attributes \"key=value,key=value\" edits a prefab instance's stored attributes, code or file prefab (a car's paint_color_r/g/b, paint_preset, camera_follows, telemetry, drivable); they apply after world_save and the next world load.",
  {
    id: z.string(),
    name: z.string().optional(),
    active: z.boolean().optional(),
    transient: z.boolean().optional(),
    parent_id: z.string().optional(),
    tags: z.string().optional(),
    tags_mode: z.enum(["replace", "merge"]).optional(),
    prefab_attributes: z.string().optional(),
  },
  "entity_update",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_clone",
  "Clone an entity hierarchy in edit mode, optionally renaming, reparenting, and selecting the clone.",
  {
    id: z.string(),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    select: z.boolean().optional(),
  },
  "entity_clone",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_move_index",
  "Move an entity to a sibling/root index in edit mode.",
  {
    id: z.string(),
    index: z.number().int().min(0),
  },
  "entity_move_index",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_delete",
  "Delete an entity in edit mode.",
  {
    id: z.string(),
  },
  "entity_delete",
  { annotations: destructive_tool, outputSchema: output_schemas.delete_receipt },
);

register_tool(
  "entity_delete_children",
  "Delete all direct children of an entity immediately in edit mode and return any remaining direct children.",
  {
    id: z.string(),
  },
  "entity_delete_children",
  { annotations: destructive_tool, outputSchema: output_schemas.delete_receipt },
);

register_tool(
  "entity_select",
  "Select an entity by id in edit mode.",
  {
    id: z.string(),
  },
  "entity_select",
  { annotations: edit_tool, outputSchema: output_schemas.selection_get },
);

register_tool(
  "entity_set_transform",
  "Set an entity transform in edit mode, parent-local by default or in world space with space world.",
  transform_set_args,
  "entity_set_transform",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_local_tool(
  "entity_set_transform_batch",
  {
    title: "entity set transform batch",
    description: "Set many entity transforms in edit mode through one native engine batch command, parent-local by default or world per item with space world.",
    inputSchema: {
      items: z.array(z.object(transform_set_args)).min(1).max(64),
    },
    outputSchema: output_schemas.transform_batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) =>
  {
    const args = { count: items.length };
    const keys = Object.keys(transform_set_args);
    for (let i = 0; i < items.length; i++)
    {
      for (const key of keys)
      {
        if (items[i][key] !== undefined && items[i][key] !== null)
        {
          args[`item_${i}_${key}`] = items[i][key];
        }
      }
    }

    const result = await send_engine_command("entity_set_transform_batch", args);
    return tool_result({
      ...result,
      updated_count: result.updated_count ?? result.updated?.length ?? 0,
    });
  },
);

register_tool(
  "entity_render_materials",
  "Read render material names for an entity and optionally its descendants. Use before destructive rebuilds that must preserve materials.",
  {
    id: z.string(),
    include_descendants: z.boolean().optional(),
  },
  "entity_render_materials",
  { annotations: read_only, outputSchema: output_schemas.entity_render_materials },
);
