/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// generated meshes, their arguments cleaned up and bound to entities, and the compounds built from them

import { parametric_shapes } from "../building_blocks.mjs";
import { build_construction_grammar } from "../construction_grammar.mjs";
import { register_assistant_asset } from "./resources.mjs";
import { shared } from "./shared.mjs";

function generated_asset_name(value)
{
  return String(value ?? "generated_mesh").trim().toLowerCase().replace(/[^a-z0-9_-]+/g, "_").replace(/^_+|_+$/g, "") ||
    "generated_mesh";
}

function flatten_points(value, dimensions)
{
  if (!Array.isArray(value))
  {
    return value;
  }
  if (value.every((entry) => Number.isFinite(entry)))
  {
    return value;
  }
  const keys = dimensions === 2 ? ["x", "y"] : ["x", "y", "z"];
  return value.flatMap((entry) =>
  {
    if (Array.isArray(entry))
    {
      return entry.slice(0, dimensions);
    }
    if (entry && typeof entry === "object")
    {
      return keys.map((key) => entry[key]);
    }
    return [entry];
  });
}

function flatten_loft_profiles(profiles)
{
  if (!Array.isArray(profiles) || profiles.length === 0)
  {
    return { loft_profiles: profiles };
  }
  if (profiles.every((entry) => Number.isFinite(entry)))
  {
    return { loft_profiles: profiles };
  }
  const flattened = profiles.map((profile) => flatten_points(profile, 2));
  const point_count = flattened[0]?.length ? flattened[0].length / 2 : 0;
  return { loft_profiles: flattened.flat(), loft_profile_points: point_count };
}

export function normalize_mesh_arguments(args)
{
  const loft = flatten_loft_profiles(args.loft_profiles);
  const normalized = {
    ...args,
    profile: flatten_points(args.profile, 2),
    path_points: flatten_points(args.path_points, 3),
    loft_profiles: loft.loft_profiles,
    ...(loft.loft_profile_points ? { loft_profile_points: loft.loft_profile_points } : {}),
  };
  // closed outlines are implicit in the engine, a repeated first point used to be appended here
  // and was then rejected as a zero length edge, the engine now strips one if the agent sends it
  return normalized;
}

export async function bind_generated_mesh(run, args)
{
  let mesh = args.mesh;
  if (!mesh)
  {
    const render = await run.tool("component_get", { id: args.id, type: "render" });
    mesh = render.component?.properties?.mesh;
  }
  if (!mesh)
  {
    return { ok: false, error: "mesh is required when the entity has no render mesh" };
  }

  const render = await run.tool("render_set_mesh", { id: args.id, mesh, material: args.material });
  if (!render.ok)
  {
    return render;
  }
  if (!render.entity?.components?.includes("physics"))
  {
    const added = await run.tool("entity_add_component", { id: args.id, type: "physics" });
    if (!added.ok)
    {
      return added;
    }
  }
  const body_type = args.body_type ?? (args.mode === "mesh" ? "mesh" : "mesh_convex");
  const properties = [
    ["body_type", body_type],
    ["static", args.static ?? true],
    ["kinematic", args.kinematic ?? false],
    ["mass", args.mass ?? 1],
    ["friction", args.friction ?? 0.5],
    ["restitution", args.restitution ?? 0],
  ];
  const mapped = { id: args.id, type: "physics", count: properties.length };
  for (let index = 0; index < properties.length; index++)
  {
    mapped[`property_${index}`] = properties[index][0];
    mapped[`value_${index}`] = properties[index][1];
  }
  const physics = await run.tool("component_set_batch", mapped);
  return { ...physics, render };
}

function normalized_mesh_arguments(args)
{
  const known_shapes = new Set(parametric_shapes);
  const nested =
    (
      typeof args.shape === "object" ? args.shape : null
    ) ??
    (
      typeof args.generator === "object" ? args.generator : null
    ) ??
    args.geometry ??
    (
      typeof args.mesh === "object" ? args.mesh : null
    ) ??
    {};
  const shape =
    (
      typeof args.shape === "string" ? args.shape : null
    ) ??
    (
      typeof args.generator === "string" ? args.generator : null
    ) ??
    nested.shape ??
    nested.type ??
    (
      known_shapes.has(args.path) ? args.path : null
    );
  const name = generated_asset_name(args.name ?? shape);
  const normalized = {
    ...nested,
    ...args,
    shape,
    path: (known_shapes.has(args.path) ? null : args.path) ?? args.mesh_path ?? `meshes/${name}.mesh`,
  };
  const modifiers = Array.isArray(normalized.modifiers) ? normalized.modifiers : [];
  for (const modifier of modifiers)
  {
    if (!modifier || typeof modifier !== "object")
    {
      continue;
    }
    const type = String(modifier.type ?? "").toLowerCase();
    if (type === "radial_array")
    {
      normalized.radial_count = modifier.count ?? normalized.radial_count;
      normalized.radial_axis = modifier.axis ?? normalized.radial_axis;
      normalized.radial_radius = modifier.radius ?? normalized.radial_radius;
      normalized.radial_step_degrees = modifier.step_degrees ?? normalized.radial_step_degrees;
    }
    else if (type === "linear_array")
    {
      normalized.linear_count = modifier.count ?? normalized.linear_count;
      normalized.linear_step = modifier.step ?? normalized.linear_step;
    }
    else if (type === "shell")
    {
      normalized.shell_thickness = modifier.thickness ?? normalized.shell_thickness;
    }
    else if (type === "taper")
    {
      normalized.taper_start = modifier.start ?? normalized.taper_start;
      normalized.taper_end = modifier.end ?? normalized.taper_end;
    }
  }
  normalized.rotation_euler = normalized.rotation_euler ?? normalized.rotation;
  if (shape === "revolved_profile" && Number.isFinite(normalized.segments))
  {
    normalized.segments = Math.min(64, Math.max(3, Math.trunc(normalized.segments)));
  }
  if (shape === "rounded_box" && Array.isArray(normalized.size) && normalized.size.length === 3)
  {
    const radius_limit = Math.min(...normalized.size) * 0.49;
    if (Number.isFinite(normalized.radius) && radius_limit > 0)
    {
      normalized.radius = Math.min(Math.max(normalized.radius, 0.0005), radius_limit);
    }
  }
  return normalized;
}

export async function generate_mesh(run, args)
{
  const normalized = normalized_mesh_arguments(args);
  if (!normalized.shape)
  {
    return {
      ok: true,
      introspection: true,
      required: ["shape"],
      optional: ["path", "name", "parent_id", "position", "size", "material"],
      example: { shape: "beveled_box", size: [1, 1, 1], bevel: 0.1 },
    };
  }
  const generated = await run.tool("mesh_generate", normalized);
  if (!generated.ok)
  {
    return generated;
  }
  if (shared.context)
  {
    await register_assistant_asset(shared.context, "mesh_generate", normalized, generated);
  }

  const should_create_entity =
    Boolean(args.name) && (Boolean(args.parent_id) || Boolean(args.position) || Boolean(args.material));
  if (!should_create_entity)
  {
    return generated;
  }
  const created = await run.tool("entity_create_empty", { name: args.name, parent_id: args.parent_id });
  if (!created.ok)
  {
    return { ...created, generated };
  }
  if (normalized.position || normalized.rotation_euler || normalized.scale)
  {
    const transformed = await run.tool(
      "entity_set_transform",
      {
        id: created.entity.id,
        position: normalized.position,
        rotation_euler: normalized.rotation_euler,
        scale: normalized.scale,
      },
    );
    if (!transformed.ok)
    {
      return { ...transformed, generated, entity: created.entity };
    }
  }
  const bind_args = {
    id: created.entity.id,
    mesh: generated.resource?.path ?? normalized.path,
    material: args.material,
    body_type: args.body_type,
    static: args.static,
    kinematic: args.kinematic,
    mass: args.mass,
    friction: args.friction,
    restitution: args.restitution,
  };
  const collision_requested =
    args.with_physics === true || args.collision === true || (args.collision && typeof args.collision === "object") ||
    Boolean(args.body_type);
  const bound = collision_requested
    ? await bind_generated_mesh(run, bind_args)
    : await run.tool("render_set_mesh", { id: bind_args.id, mesh: bind_args.mesh, material: bind_args.material });
  return { ...bound, generated, entity: created.entity };
}

export async function generate_mesh_batch(run, args)
{
  const items = Array.isArray(args.items) ? args.items : [];
  if (items.length === 0)
  {
    return {
      ok: true,
      introspection: true,
      required: ["items"],
      note: "items must contain one to 32 mesh descriptions",
    };
  }
  if (items.length > 32)
  {
    return { ok: false, error: "mesh batch cannot exceed 32 items" };
  }

  const generated = [];
  for (let index = 0; index < items.length; index++)
  {
    const result = await generate_mesh(run, { parent_id: args.parent_id, ...items[index] });
    generated.push(result);
    if (!result.ok)
    {
      return {
        ok: false,
        generated,
        generated_count: index,
        failed_index: index,
        error: result.error ?? "mesh batch item failed",
      };
    }
  }
  return { ok: true, generated, generated_count: generated.length };
}

export async function create_compound(run, args)
{
  const parts = Array.isArray(args.parts) ? args.parts : [];
  if (!args.name || parts.length === 0)
  {
    return {
      ok: true,
      introspection: true,
      required: ["name", "parts"],
      note: "each part requires exactly one of mesh or shape",
    };
  }
  const root = await run.tool("entity_create_empty", { name: args.name, parent_id: args.parent_id });
  if (!root.ok)
  {
    return root;
  }
  if (args.position || args.rotation_euler || args.scale)
  {
    const transformed = await run.tool(
      "entity_set_transform",
      { id: root.entity.id, position: args.position, rotation_euler: args.rotation_euler, scale: args.scale },
    );
    if (!transformed.ok)
    {
      return transformed;
    }
  }

  const completed_parts = [];
  for (let index = 0; index < parts.length; index++)
  {
    const part = parts[index];
    let result;
    if (part.shape)
    {
      result = await generate_mesh(
        run,
        {
          ...part,
          name: part.name ?? `${args.name}_${index}`,
          parent_id: root.entity.id,
          path:
            part.mesh_path ?? `${args.asset_directory ?? "meshes"}/${generated_asset_name(args.name)}_${index}.mesh`,
        },
      );
    }
    else
    {
      const child = await run.tool(
        "entity_create_empty",
        { name: part.name ?? `${args.name}_${index}`, parent_id: root.entity.id },
      );
      if (!child.ok)
      {
        return child;
      }
      if (part.position || part.rotation_euler || part.scale)
      {
        await run.tool(
          "entity_set_transform",
          { id: child.entity.id, position: part.position, rotation_euler: part.rotation_euler, scale: part.scale },
        );
      }
      const collision_requested = part.with_physics === true || part.collision === true || Boolean(part.body_type);
      result = collision_requested
        ? await bind_generated_mesh(run, { ...part, id: child.entity.id })
        : await run.tool("render_set_mesh", { id: child.entity.id, mesh: part.mesh, material: part.material });
    }
    if (!result.ok)
    {
      return { ...result, root: root.entity, completed_parts, failed_index: index };
    }
    completed_parts.push(result);
  }
  let prefab = null;
  if (args.prefab_path)
  {
    prefab = await run.tool("prefab_save", { id: root.entity.id, path: args.prefab_path });
    if (!prefab.ok)
    {
      return { ...prefab, root: root.entity, completed_parts };
    }
    if (shared.context && !shared.context.authoring_root_id)
    {
      await register_assistant_asset(
        shared.context,
        "prefab_save",
        { name: args.name, path: args.prefab_path, tags: args.tags, constraints: args.constraints },
        prefab,
      );
    }
  }
  return { ok: true, root: root.entity, completed_parts, completed_count: completed_parts.length, prefab };
}

export async function create_construction_grammar(run, args)
{
  const materials = (args.materials && typeof args.materials === "object") ? args.materials : {};
  const grammar_args = {
    ...args,
    primary_material:
      args.primary_material ?? materials.structure ?? materials.frame ?? materials.wall ?? materials.floor,
    secondary_material: args.secondary_material ?? materials.wall ?? materials.floor ?? materials.roof,
    accent_material: args.accent_material ?? materials.accent,
    glass_material: args.glass_material ?? materials.glass,
    emissive_material: args.emissive_material ?? materials.emissive,
  };
  let grammar;
  try
  {
    grammar = build_construction_grammar(grammar_args);
  }
  catch (error)
  {
    return { ok: false, code: "invalid_arguments", error: error.message };
  }

  const compound = await create_compound(run, { ...grammar_args, parts: grammar.parts });
  if (!compound.ok)
  {
    return { ...compound, grammar: grammar.metadata };
  }
  if (compound.root?.id && Array.isArray(args.tags) && args.tags.length > 0)
  {
    await run.tool("entity_update", { id: compound.root.id, tags: args.tags, tags_mode: "merge" });
  }
  let snap = null;
  if (compound.root?.id && args.snap_mode)
  {
    snap = await run.tool(
      "entity_snap",
      {
        id: compound.root.id,
        mode: args.snap_mode,
        target: args.snap_target,
        offset: args.snap_offset,
        align_to_surface: args.align_to_surface,
      },
    );
    if (!snap.ok)
    {
      return {
        ...snap,
        root: compound.root,
        completed_parts: compound.completed_parts,
        completed_count: compound.completed_count,
        grammar: grammar.metadata,
      };
    }
  }
  return { ...compound, grammar: grammar.metadata, snap };
}
