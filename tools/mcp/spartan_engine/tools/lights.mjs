/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { send_engine_command } from "../core/engine_session.mjs";
import { edit_tool, register_local_tool, tool_result } from "../core/registry.mjs";
import { calibrate_existing_light } from "../light_calibration.mjs";
import { output_schemas } from "../schemas.mjs";
import { entity_identity_args, vector3, vector4 } from "./shapes.mjs";

const light_type = z.enum(["directional", "point", "spot", "area"]);

const light_create_args = {
  name: z.string().optional(),
  parent_id: z.string().optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  light_type: light_type.optional().describe("point, spot, area, or directional"),
  color: vector4.optional(),
  temperature: z.number().optional().describe("kelvin"),
  intensity: z.number().optional().describe("lux for directional, lumens otherwise; weak values are replaced by calibrated defaults"),
  range: z.number().optional().describe("meters, point/spot/area"),
  angle_degrees: z.number().optional().describe("spot cone degrees"),
  area_width: z.number().optional().describe("area light width in meters"),
  area_height: z.number().optional().describe("area light height in meters"),
  shadows: z.boolean().optional(),
  volumetric: z.boolean().optional().describe("deprecated compatibility argument; scattering is automatic for all lights, adjust world mist density instead"),
  draw_distance: z.number().optional(),
  shadow_distance: z.number().optional(),
  volumetric_distance: z.number().optional(),
  calibrated: z.boolean().optional().describe("default true; set false only for intentionally weak lights"),
  ...entity_identity_args,
};

register_local_tool(
  "entity_create_light",
  {
    title: "entity create light",
    description: [
      "Create a fully initialized light in one call. Always prefer this over entity_create_empty + entity_add_component light + component_set.",
      "intensity is lux for directional and lumens for point/spot/area. Visible blockout defaults: point/spot 8500, area 12000, directional 120000.",
      "Values below the per-type floor are replaced with calibrated defaults unless calibrated is false.",
      "Also initializes color, temperature, range, angle_degrees, area size, shadows, and draw/shadow distances for the light type.",
    ].join(" "),
    inputSchema: light_create_args,
    outputSchema: output_schemas.entity,
    annotations: edit_tool,
  },
  async (args) => tool_result(await send_engine_command("entity_create_light", args)),
);

register_local_tool(
  "entity_create_light_batch",
  {
    title: "entity create light batch",
    description: "Create up to 64 calibrated lights in one native engine request. Returns completed lights and a failed index if an item fails.",
    inputSchema: {
      items: z.array(z.object(light_create_args)).min(1).max(64),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) =>
  {
    const args = {
      count: items.length,
    };
    const keys = Object.keys(light_create_args);
    for (let index = 0; index < items.length; index++)
    {
      for (const key of keys)
      {
        if (items[index][key] !== undefined && items[index][key] !== null)
        {
          args[`item_${index}_${key}`] = items[index][key];
        }
      }
    }
    return tool_result(await send_engine_command("entity_create_light_batch", args));
  },
);

register_local_tool(
  "lights_calibrate",
  {
    title: "lights calibrate",
    description: [
      "Calibrate every light in the scene, or lights under an optional parent, using photometric defaults based on light type and entity name role.",
      "Sets color, temperature, intensity, range, and type-specific fields. Specialty car lights stay intentionally dim: brake ~180 lm, exhaust ~90 lm, headlights ~3200 lm.",
      "Blockout/yard/warehouse/canopy lights use visible lumen defaults. Prefer this over execute_lua or many component_set calls.",
    ].join(" "),
    inputSchema: {
      parent_id: z.string().optional().describe("optional parent entity id; when set, only lights under that hierarchy are calibrated"),
      limit: z.number().int().min(1).max(1000).optional(),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async (args) =>
  {
    const limit = args.limit ?? 1000;
    const found = await send_engine_command("entity_find_by_component", { type: "light", limit });
    if (!found.ok)
    {
      return tool_result(found);
    }

    const entities = Array.isArray(found.entities) ? found.entities : [];
    const role_counts = {};
    const updated = [];
    let skipped = 0;

    for (const entity of entities)
    {
      const id = entity?.id;
      if (!id)
      {
        skipped++;
        continue;
      }

      if (args.parent_id)
      {
        let current = entity;
        let under_parent = current.id === args.parent_id;
        let guard = 0;
        while (!under_parent && current?.parent_id && guard < 32)
        {
          if (current.parent_id === args.parent_id)
          {
            under_parent = true;
            break;
          }
          const parent = await send_engine_command("entity_get", { id: current.parent_id });
          if (!parent.ok || !parent.entity)
          {
            break;
          }
          current = parent.entity;
          under_parent = current.id === args.parent_id;
          guard++;
        }
        if (!under_parent)
        {
          skipped++;
          continue;
        }
      }

      const component = await send_engine_command("component_get", { id, type: "light" });
      if (!component.ok)
      {
        skipped++;
        continue;
      }

      const properties = component.component?.properties ?? component.properties ?? {};
      const plan = calibrate_existing_light(entity.name, properties);
      const items = Object.entries(plan.updates).map(([property, value]) => ({ property, value }));
      if (items.length === 0)
      {
        skipped++;
        continue;
      }

      const mapped = {
        id,
        type: "light",
        count: items.length,
      };
      for (let i = 0; i < items.length; i++)
      {
        mapped[`property_${i}`] = items[i].property;
        mapped[`value_${i}`] = items[i].value;
      }

      const result = await send_engine_command("component_set_batch", mapped);
      if (!result.ok)
      {
        return tool_result({
          ...result,
          updated_count: updated.length,
          skipped_count: skipped,
          role_counts,
          failed_id: id,
        });
      }

      role_counts[plan.role] = (role_counts[plan.role] ?? 0) + 1;
      updated.push({ id, name: entity.name, role: plan.role, light_type: plan.light_type, intensity: plan.updates.intensity, range: plan.updates.range });
    }

    return tool_result({
      ok: true,
      updated_count: updated.length,
      skipped_count: skipped,
      role_counts,
      updated: updated.slice(0, 32),
    });
  },
);
