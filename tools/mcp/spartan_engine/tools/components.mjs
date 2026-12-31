/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { destructive_tool, edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";
import { component_type, vector3 } from "./shapes.mjs";

const numeric_array = z.array(z.number()).min(2).max(16);

const component_value = z.union([z.string(), z.number(), z.boolean(), numeric_array]);

register_tool("component_types", "List valid Spartan component type names.", {}, "component_types", {
  annotations: read_only,
  outputSchema: output_schemas.component_types,
});

register_tool(
  "entity_add_component",
  "Add a component to an entity in edit mode.",
  {
    id: z.string(),
    type: component_type,
  },
  "entity_add_component",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "entity_remove_component",
  "Remove a component from an entity in edit mode.",
  {
    id: z.string(),
    type: component_type,
  },
  "entity_remove_component",
  { annotations: destructive_tool, outputSchema: output_schemas.entity },
);

register_tool(
  "component_get",
  "Read editable properties and registered raw members for a component on an entity.",
  {
    id: z.string(),
    type: component_type,
  },
  "component_get",
  { annotations: read_only, outputSchema: output_schemas.component_get },
);

register_tool(
  "component_set",
  "Set one component property or registered raw member on an entity. Vector, color, bounding box, quaternion, and matrix values are arrays.",
  {
    id: z.string(),
    type: component_type,
    property: z.string(),
    value: component_value,
  },
  "component_set",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.component_set,
  },
);

register_tool(
  "component_set_batch",
  "Set many component properties or registered raw members on one entity component in a single engine command.",
  {
    id: z.string(),
    type: component_type,
    items: z.array(z.object({
      property: z.string(),
      value: component_value,
    })).min(1).max(128),
  },
  "component_set_batch",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.component_set_batch,
    map_args: (args) =>
    {
      const mapped = {
        id: args.id,
        type: args.type,
        count: args.items.length,
      };
      for (let i = 0; i < args.items.length; i++)
      {
        mapped[`property_${i}`] = args.items[i].property;
        mapped[`value_${i}`] = args.items[i].value;
      }
      return mapped;
    },
  },
);

register_tool(
  "component_action",
  [
    "Invoke deterministic component methods that are not simple property writes.",
    "Supported actions include terrain generate; spline generate_road_mesh, clear_road_mesh, spawn_instances, clear_instances, resample_control_points (value = spacing meters, default 40), simplify_control_points (value = tolerance meters, default 2); particle_system apply_preset and trigger_burst; physics apply_force and vehicle utility actions; audio_source play and stop; light fit_to_mesh; camera focus_selected. Camera focus_selected is for one render component, not hierarchy visual review; use viewport_frame for scenes.",
  ].join(" "),
  {
    id: z.string(),
    type: component_type,
    action: z.enum([
      "generate",
      "generate_road_mesh",
      "clear_road_mesh",
      "spawn_instances",
      "clear_instances",
      "resample_control_points",
      "simplify_control_points",
      "apply_preset",
      "trigger_burst",
      "apply_force",
      "sync_wheel_offsets",
      "reset_tire_wear",
      "shift_up",
      "shift_down",
      "shift_to_neutral",
      "draw_debug_visualization",
      "play",
      "stop",
      "fit_to_mesh",
      "focus_selected",
    ]),
    preset: z.string().optional(),
    value: z.union([z.string(), z.number()]).optional(),
    count: z.number().optional(),
    force: vector3.optional(),
    mode: z.enum(["constant", "force", "impulse"]).optional(),
  },
  "component_action",
  { annotations: edit_tool, outputSchema: output_schemas.component_action },
);
