/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// what the agent can ask about the tools, the maintainers' list and the engine itself

import { append_advice, read_advice, resolve_advice } from "../../advice_to_maintainers.mjs";
import { parametric_shapes } from "../../building_blocks.mjs";
import { read_debug_log } from "../../debug_log.mjs";
import { engine_tool_names } from "../tool_names.mjs";

// an answer ends the command, undefined hands it on to the engine as it is
export const knowledge_commands = {
  async advice_to_maintainers_read()
  {
    return { ok: true, text: await read_advice() };
  },

  async advice_to_maintainers_append({ args })
  {
    // a report without a kind is still worth keeping, anything not called a bug is a ux request
    const kind = /bug/i.test(String(args.kind ?? args.type ?? args.section ?? "")) ? "bug" : "ux";
    const note = args.note ?? args.text ?? args.advice ?? args.content;
    if (!note)
    {
      return {
        ok: false,
        error: "advice_to_maintainers_append needs a note, pass {kind, note}",
        code: "invalid_arguments",
      };
    }
    try
    {
      return { ok: true, ...(await append_advice(kind, note)) };
    }
    catch (error)
    {
      return { ok: false, error: error.message, code: "advice_to_maintainers_update_failed" };
    }
  },

  async advice_to_maintainers_resolve({ args })
  {
    try
    {
      return { ok: true, ...(await resolve_advice(args.match ?? args.text)) };
    }
    catch (error)
    {
      return { ok: false, error: error.message, code: "advice_to_maintainers_update_failed" };
    }
  },

  async spartan_status({ run })
  {
    const ping = await run.tool("ping", {});
    const engine = ping.ok ? await run.tool("engine_status", {}) : null;
    return { ok: ping.ok && Boolean(engine?.ok), ping, engine };
  },

  async search_capabilities({ args })
  {
    const terms = String(args.query ?? "").toLowerCase().split(/[^a-z0-9_]+/g).filter(Boolean);
    const tools = [...engine_tool_names]
      .filter((name) => terms.length === 0 || terms.some((term) => name.includes(term)),
      )
      .slice(0, args.limit ?? 25);
    return { ok: true, tools };
  },

  async get_capability_details({ args })
  {
    const tool = args.tool ?? args.name;
    const details = {
      scene_plan_create: {
        required: ["plan"],
        note: "plan requires root_name, purpose, scale_reference, zones, elements, relationships, lighting, and quality_goals",
      },
      material_palette_create: {
        required: ["materials"],
        note: "each material requires name and can include base_color, roughness, and metallic",
      },
      construction_grammar_suggest: { required: ["purpose"], optional: ["limit"] },
      entity_create_primitive_batch: {
        required: ["items"],
        note: "each item uses primitive_type or type, name, transform, material, and parent_id",
      },
      mesh_generate: { required: ["shape", "path"], note: "name and placement fields also create and bind an entity" },
      compound_create: { required: ["name", "parts"] },
      resource_read: {
        material_read: {
          required_one_of: ["name", "path"],
          note: "pass exactly one material name or path, this dispatches to material_get",
        },
        resource_list: {
          optional: ["type", "limit", "offset"],
          note: "pass no name or path, empty arguments list all resources",
        },
      },
      prefab_create: {
        alias_for: "prefab_save",
        note:
          "uses prefab_save arguments, focused runs defer this alias because the finalizer owns the only prefab save",
      },
      entity_list_children: {
        required_one_of: ["id", "name"],
        optional: ["limit"],
        note: "expands one level of children into id, name, components and local transform",
      },
      entity_describe: { alias_for: "entity_get" },
      advice_to_maintainers_report: {
        alias_for: "advice_to_maintainers_append",
        note: "pass {kind, note}, kind is bug or ux and defaults to ux",
      },
      spartan_engine_command: {
        required: ["command"],
        optional: ["args"],
        note: "forwards {command, args} to the named engine command",
      },
      async_task_start: {
        required: ["tool"],
        optional: ["args"],
        note: "args must be an object, async_task_start, async_task_get, and async_task_list cannot be nested",
      },
      async_task_get: { required: ["id"] },
      async_task_list: { required: [] },
    };
    return {
      ok: Boolean(details[tool]),
      tool,
      details: details[tool] ?? { note: "pass the documented native command arguments directly" },
    };
  },

  async mesh_geometry_capabilities()
  {
    return {
      ok: true,
      generators: parametric_shapes,
      modifiers: ["taper", "bend", "mirror", "shell", "linear_array", "radial_array"],
      openings: { available: true, generators: ["wall_opening", "wall_openings"] },
      profiles: {
        concave_extrusion: true,
        variable_loft: true,
        variable_sweep_scale: true,
        variable_sweep_twist: true,
      },
      collision: { generated_mesh: true, generated_convex: true, tool: "mesh_physics_bind" },
      booleans: {
        union: { available: false, alternative: "compound_create" },
        subtract: { available: false, alternative: "wall_opening" },
        intersect: { available: false },
      },
    };
  },

  async debug_log_read({ args })
  {
    const text = await read_debug_log(args.limit ?? 80);
    const filter = String(args.filter ?? "").toLowerCase();
    return {
      ok: true,
      text: filter ? text.split(/\r?\n/).filter((line) => line.toLowerCase().includes(filter)).join("\n") : text,
    };
  },
};
