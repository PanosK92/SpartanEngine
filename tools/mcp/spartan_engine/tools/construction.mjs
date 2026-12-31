/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { build_construction_grammar, construction_grammar_names, suggest_construction_grammars } from "../construction_grammar.mjs";
import { send_engine_command } from "../core/engine_session.mjs";
import { edit_tool, read_only, register_local_tool, tool_registry, tool_result } from "../core/registry.mjs";
import { output_schemas, structured_error } from "../schemas.mjs";
import { bind_mesh_physics, engine_mesh_args, parametric_mesh_args, parametric_shape, validate_parametric_mesh_args } from "./meshes.mjs";
import { positive_vector3, safe_asset_name, transform_space, vector3 } from "./shapes.mjs";

const { path: mesh_output_path_schema, ...compound_geometry_args } = parametric_mesh_args;
const compound_part_args = {
  ...compound_geometry_args,
  name: z.string(),
  mesh: z.string().optional().describe("cached mesh name or mesh file path"),
  shape: parametric_shape.optional(),
  mesh_path: mesh_output_path_schema.optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  material: z.string().optional(),
  with_physics: z.boolean().optional().describe("give the part collision, static convex unless body_type or physics_static say otherwise"),
  collision: z.boolean().optional().describe("same as with_physics"),
  body_type: z.enum(["mesh", "mesh_convex"]).optional(),
  physics_static: z.boolean().optional(),
  physics_kinematic: z.boolean().optional(),
  physics_mass: z.number().positive().optional(),
  physics_friction: z.number().min(0).optional(),
  physics_restitution: z.number().min(0).max(1).optional(),
};

function short_hash(value)
{
  let hash = 2166136261;
  const text = JSON.stringify(value);
  for (let i = 0; i < text.length; i++)
  {
    hash ^= text.charCodeAt(i);
    hash = Math.imul(hash, 16777619);
  }
  return (hash >>> 0).toString(16).padStart(8, "0");
}

register_local_tool(
  "compound_create",
  {
    title: "compound create",
    description: "Create an editable compound object from parametric or cached mesh parts with per-part materials and transforms. Parts have no collision unless with_physics (or collision) or body_type is set, then static convex by default. Optionally save the hierarchy as a prefab.",
    inputSchema: {
      name: z.string(),
      parent_id: z.string().optional(),
      position: vector3.optional().describe("root position, local to parent_id unless space is world; part positions are always local to the root"),
      rotation_euler: vector3.optional(),
      scale: vector3.optional(),
      space: transform_space,
      asset_directory: z.string().optional().describe("generated mesh directory, always constrained to cache/mcp/blockout/meshes"),
      prefab_path: z.string().optional(),
      parts: z.array(z.object(compound_part_args)).min(1).max(64),
    },
    outputSchema: output_schemas.compound_create,
    annotations: edit_tool,
  },
  async ({
    name,
    parent_id,
    position,
    rotation_euler,
    scale,
    space,
    asset_directory = "cache/mcp/blockout/meshes",
    prefab_path,
    parts,
  }) =>
  {
    const root_result = await send_engine_command("entity_create_empty", { name, parent_id });
    if (!root_result.ok)
    {
      return tool_result(root_result);
    }

    let root = root_result.entity;
    if (position || rotation_euler || scale)
    {
      const transform_result = await send_engine_command(
        "entity_set_transform",
        {
          id: root.id,
          position,
          rotation_euler,
          scale,
          space,
        },
      );
      if (!transform_result.ok)
      {
        return tool_result({
          ...transform_result,
          root,
          completed_parts: [],
        });
      }
      root = transform_result.entity ?? root;
    }

    const completed_parts = [];
    const directory = asset_directory.replace(/[\\/]+$/g, "");
    for (let i = 0; i < parts.length; i++)
    {
      const part = parts[i];
      if (Boolean(part.mesh) === Boolean(part.shape))
      {
        return tool_result({
          ok: false,
          error: "each compound part requires exactly one of mesh or shape",
          failed_index: i,
          root,
          completed_parts,
        });
      }

      let mesh = part.mesh;
      let generated = null;
      if (part.shape)
      {
        const signature = Object.fromEntries(
          Object.keys(compound_geometry_args)
            .filter((key) => key !== "reuse_existing")
            .map((key) => [key, part[key]]),
        );
        try
        {
          validate_parametric_mesh_args(signature);
        }
        catch (error)
        {
          return tool_result({
            ok: false,
            error: error.message,
            code: "invalid_arguments",
            failed_index: i,
            root,
            completed_parts,
          });
        }

        const uses_generated_path = !part.mesh_path;
        const path = part.mesh_path ??
          `${directory}/${safe_asset_name(name)}_${i}_${safe_asset_name(part.name)}_${short_hash(signature)}.mesh`;
        generated = await send_engine_command(
          "mesh_generate",
          engine_mesh_args({
            ...signature,
            path,
            reuse_existing: uses_generated_path ||
              Boolean(part.reuse_existing),
          }),
        );
        if (!generated.ok)
        {
          return tool_result({
            ...generated,
            failed_index: i,
            root,
            completed_parts,
          });
        }
        mesh = generated.resource?.path ?? path;
      }

      const child_result = await send_engine_command("entity_create_empty", { name: part.name, parent_id: root.id });
      if (!child_result.ok)
      {
        return tool_result({
          ...child_result,
          failed_index: i,
          root,
          completed_parts,
        });
      }

      const child = child_result.entity;
      if (part.position || part.rotation_euler || part.scale)
      {
        const transform_result = await send_engine_command(
          "entity_set_transform",
          {
            id: child.id,
            position: part.position,
            rotation_euler: part.rotation_euler,
            scale: part.scale,
          },
        );
        if (!transform_result.ok)
        {
          return tool_result({
            ...transform_result,
            failed_index: i,
            root,
            completed_parts,
          });
        }
      }

      const collision_requested = part.with_physics === true || part.collision === true || Boolean(part.body_type);
      const render_result = collision_requested
        ? await bind_mesh_physics({
          id: child.id,
          mesh,
          material: part.material,
          body_type: part.body_type ?? "mesh_convex",
          static: part.physics_static ?? true,
          kinematic: part.physics_kinematic ?? false,
          mass: part.physics_mass ?? 1,
          friction: part.physics_friction ?? 0.5,
          restitution: part.physics_restitution ?? 0,
        })
        : await send_engine_command("render_set_mesh", { id: child.id, mesh, material: part.material });
      if (!render_result.ok)
      {
        return tool_result({
          ...render_result,
          failed_index: i,
          root,
          completed_parts,
        });
      }

      completed_parts.push({
        entity: child,
        mesh,
        generated,
      });
    }

    let prefab = null;
    if (prefab_path)
    {
      prefab = await send_engine_command("prefab_save", { id: root.id, path: prefab_path });
      if (!prefab.ok)
      {
        return tool_result({
          ...prefab,
          root,
          completed_parts,
        });
      }
    }

    return tool_result({
      ok: true,
      root,
      completed_parts,
      completed_count: completed_parts.length,
      prefab,
    });
  },
);

register_local_tool(
  "construction_grammar_suggest",
  {
    title: "construction grammar suggest",
    description: "Rank reusable construction assemblies for a semantic purpose before creating geometry.",
    inputSchema: {
      purpose: z.string().min(1),
      limit: z.number().int().min(1).max(8).optional(),
    },
    annotations: read_only,
  },
  async ({ purpose, limit }) => tool_result({
    ok: true,
    suggestions: suggest_construction_grammars(purpose, limit ?? 5),
  }),
);

register_local_tool(
  "construction_grammar_create",
  {
    title: "construction grammar create",
    description: "Create an editable reusable assembly from a construction grammar, including openings, roofs, circulation, frames, facades, room shells, storefront bays, warehouse bays, and boarding gates.",
    inputSchema: {
      grammar: z.enum(construction_grammar_names),
      name: z.string().min(1),
      parent_id: z.string().optional(),
      position: vector3.optional(),
      rotation_euler: vector3.optional(),
      scale: vector3.optional(),
      size: positive_vector3.optional(),
      rows: z.number().int().min(1).max(5).optional(),
      columns: z.number().int().min(1).max(8).optional(),
      count: z.number().int().min(1).max(32).optional(),
      spacing: z.number().positive().optional(),
      thickness: z.number().positive().optional(),
      pitch_degrees: z.number().min(8).max(65).optional(),
      step_count: z.number().int().min(2).max(32).optional(),
      support_style: z.enum(["square", "round"]).optional(),
      path_points: z.array(vector3).min(2).max(32).optional(),
      snap_mode: z.enum(["floor", "wall", "ceiling", "surface"]).optional(),
      snap_target: vector3.optional(),
      snap_offset: z.number().optional(),
      align_to_surface: z.boolean().optional(),
      primary_material: z.string().optional(),
      secondary_material: z.string().optional(),
      accent_material: z.string().optional(),
      glass_material: z.string().optional(),
      emissive_material: z.string().optional(),
      asset_directory: z.string().optional(),
      prefab_path: z.string().optional(),
    },
    outputSchema: output_schemas.construction_grammar,
    annotations: edit_tool,
  },
  async (args) =>
  {
    let grammar;
    try
    {
      grammar = build_construction_grammar(args);
    }
    catch (error)
    {
      return tool_result(structured_error(error.message, { code: "invalid_arguments" }));
    }

    const compound_tool = tool_registry.get("compound_create");
    const compound_result = await compound_tool.handler({
      name: args.name,
      parent_id: args.parent_id,
      position: args.position,
      rotation_euler: args.rotation_euler,
      scale: args.scale,
      asset_directory: args.asset_directory,
      prefab_path: args.prefab_path,
      parts: grammar.parts,
    });
    const compound =
      compound_result.structuredContent ?? {
        ok: false,
        error: "construction grammar compound result is missing",
      };
    let snap = null;
    if (compound.ok && compound.root?.id && args.snap_mode)
    {
      snap = await send_engine_command(
        "entity_snap",
        {
          id: compound.root.id,
          mode: args.snap_mode,
          target: args.snap_target,
          offset: args.snap_offset,
          align_to_surface:
            args.align_to_surface,
        },
      );
      if (!snap.ok)
      {
        return tool_result({
          ...snap,
          root: compound.root,
          completed_parts:
            compound.completed_parts,
          completed_count:
            compound.completed_count,
          grammar: grammar.metadata,
        });
      }
    }
    return tool_result({
      ...compound,
      grammar: grammar.metadata,
      snap,
    });
  },
);

register_local_tool(
  "detail_pattern_create",
  {
    title: "detail pattern create",
    description: "Create reusable high-frequency scene details as one editable compound object. Patterns include keyboard keys, drawers, slats, books, buttons, cables, cushions, and wall trim.",
    inputSchema: {
      pattern: z.enum(["keyboard_keys", "drawers", "slats", "books", "buttons", "cable", "cushions", "wall_trim"]),
      name: z.string(),
      parent_id: z.string().optional(),
      position: vector3.optional(),
      rotation_euler: vector3.optional(),
      count: z.number().int().min(1).max(64).optional(),
      rows: z.number().int().min(1).max(8).optional(),
      columns: z.number().int().min(1).max(16).optional(),
      spacing: z.number().positive().optional(),
      size: vector3.optional(),
      path_points: z.array(vector3).min(2).max(64).optional(),
      material: z.string().optional(),
      accent_material: z.string().optional(),
      asset_directory: z.string().optional(),
      prefab_path: z.string().optional(),
    },
    outputSchema: output_schemas.compound_create,
    annotations: edit_tool,
  },
  async (args) =>
  {
    const parts = [];
    const count = args.count ?? 6;
    const rows = args.rows ?? 5;
    const columns = args.columns ?? 12;
    const spacing = args.spacing ?? 0.004;
    const directory = (args.asset_directory ?? "cache/mcp/blockout/meshes").replace(/[\\/]+$/g, "");
    const base_name = safe_asset_name(args.name);

    if (args.pattern === "keyboard_keys")
    {
      const key_size = args.size ?? [0.018, 0.008, 0.018];
      const total = Math.min(64, rows * columns);
      const mesh_path = `${directory}/${base_name}_key.mesh`;
      for (let index = 0; index < total; index++)
      {
        const row = Math.floor(index / columns);
        const column = index % columns;
        const row_columns = Math.min(columns, total - row * columns);
        parts.push({
          name: `key_${row}_${column}`,
          shape: "rounded_box",
          mesh_path,
          reuse_existing: true,
          size: key_size,
          radius: Math.min(...key_size) * 0.18,
          segments: 2,
          position: [
            (column - (row_columns - 1) * 0.5 + row * 0.18) * (key_size[0] + spacing),
            0,
            (row - (rows - 1) * 0.5) * (key_size[2] + spacing),
          ],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "drawers")
    {
      const drawer_size = args.size ?? [0.5, 0.18, 0.025];
      const mesh_path = `${directory}/${base_name}_drawer.mesh`;
      const knob_path = `${directory}/${base_name}_knob.mesh`;
      for (let i = 0; i < Math.min(count, 24); i++)
      {
        const y = i * (drawer_size[1] + spacing);
        parts.push({
          name: `drawer_${i}`,
          shape: "inset_panel",
          mesh_path,
          reuse_existing: true,
          size: drawer_size,
          border: Math.min(drawer_size[0], drawer_size[1]) * 0.08,
          inset: drawer_size[2] * 0.2,
          position: [0, y, 0],
          material: args.material,
        });
        parts.push({
          name: `drawer_knob_${i}`,
          shape: "rounded_cylinder",
          mesh_path: knob_path,
          reuse_existing: true,
          size: [0.025, 0.03, 0.025],
          radius: 0.0125,
          height: 0.03,
          bevel: 0.002,
          segments: 12,
          position: [0, y, drawer_size[2] * 0.8],
          rotation_euler: [90, 0, 0],
          material: args.accent_material ?? args.material,
        });
      }
    }
    else if (args.pattern === "slats" || args.pattern === "wall_trim")
    {
      const part_size = args.size ?? (args.pattern === "slats" ? [0.04, 1.0, 0.025] : [1.0, 0.08, 0.025]);
      const mesh_path = `${directory}/${base_name}_${args.pattern}.mesh`;
      for (let i = 0; i < count; i++)
      {
        parts.push({
          name: `${args.pattern}_${i}`,
          shape: "beveled_box",
          mesh_path,
          reuse_existing: true,
          size: part_size,
          bevel: Math.min(...part_size) * 0.12,
          position: args.pattern === "slats"
            ? [(i - (count - 1) * 0.5) * (part_size[0] + spacing), 0, 0]
            : [(i - (count - 1) * 0.5) * (part_size[0] + spacing), 0, 0],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "books")
    {
      for (let i = 0; i < count; i++)
      {
        const height = 0.18 + (i % 4) * 0.015;
        const width = 0.025 + (i % 3) * 0.006;
        parts.push({
          name: `book_${i}`,
          shape: "beveled_box",
          size: [width, height, 0.13],
          bevel: 0.002,
          position: [(i - (count - 1) * 0.5) * (0.04 + spacing), height * 0.5, 0],
          rotation_euler: [0, 0, (i % 5 === 0 ? -4 : 0)],
          material: i % 2 === 0
            ? args.material
            : args.accent_material ?? args.material,
        });
      }
    }
    else if (args.pattern === "buttons")
    {
      const button_size = args.size ?? [0.018, 0.008, 0.018];
      const total = Math.min(64, rows * columns);
      const mesh_path = `${directory}/${base_name}_button.mesh`;
      for (let i = 0; i < total; i++)
      {
        const row = Math.floor(i / columns);
        const column = i % columns;
        parts.push({
          name: `button_${row}_${column}`,
          shape: "rounded_cylinder",
          mesh_path,
          reuse_existing: true,
          size: button_size,
          radius: button_size[0] * 0.5,
          height: button_size[1],
          bevel: button_size[1] * 0.18,
          segments: 12,
          position: [
            (column - (columns - 1) * 0.5) * (button_size[0] + spacing),
            0,
            (row - (rows - 1) * 0.5) * (button_size[2] + spacing),
          ],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "cable")
    {
      if (!args.path_points)
      {
        return tool_result(structured_error("cable requires path_points", { code: "invalid_arguments" }));
      }
      parts.push({
        name: "cable",
        shape: "pipe",
        path_points: args.path_points,
        radius: (args.size ?? [0.012, 0.012, 0.012])[0] * 0.5,
        segments: 10,
        material: args.material,
      });
    }
    else if (args.pattern === "cushions")
    {
      const cushion_size = args.size ?? [0.45, 0.12, 0.45];
      const mesh_path = `${directory}/${base_name}_cushion.mesh`;
      for (let i = 0; i < count; i++)
      {
        parts.push({
          name: `cushion_${i}`,
          shape: "rounded_box",
          mesh_path,
          reuse_existing: true,
          size: cushion_size,
          radius: Math.min(...cushion_size) * 0.42,
          segments: 6,
          position: [(i - (count - 1) * 0.5) * (cushion_size[0] + spacing), 0, 0],
          material: args.material,
        });
      }
    }

    if (parts.length === 0 || parts.length > 64)
    {
      return tool_result(
        structured_error("detail pattern produced an invalid part count", { code: "invalid_arguments" }),
      );
    }

    const compound_tool = tool_registry.get("compound_create");
    return compound_tool.handler({
      name: args.name,
      parent_id: args.parent_id,
      position: args.position,
      rotation_euler: args.rotation_euler,
      asset_directory: args.asset_directory,
      prefab_path: args.prefab_path,
      parts,
    });
  },
);
