/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { parametric_shapes } from "../building_blocks.mjs";
import { acquire_resource_directory, send_engine_command } from "../core/engine_session.mjs";
import { edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { project_root } from "../project_paths.mjs";
import { output_schemas, structured_error } from "../schemas.mjs";
import { auto_register_world_asset } from "../world_asset_catalog.mjs";
import { constrain_generated_resources, world_resource_directory } from "../world_resources.mjs";
import { vector2, vector3 } from "./shapes.mjs";

const geometry_axis = z.enum(["x", "y", "z"]);

export const parametric_shape = z.enum(parametric_shapes);
const profile2d = z.array(z.array(z.number()).length(2)).min(3).max(128);
export const parametric_mesh_args = {
  shape: parametric_shape,
  radius_top: z.number().min(0).max(1000).optional().describe("frustum/cone top radius; radius is the bottom radius"),
  inner_radius: z.number().min(0).max(1000).optional().describe("arc/ring/tube inner radius; zero produces a solid sector"),
  start_degrees: z.number().min(-3600).max(3600).optional(),
  sweep_degrees: z.number().positive().max(360).optional().describe("arc sweep, default 90 degrees; ring/tube/disk/revolved_profile default 360"),
  path: z.string().describe("immutable mesh cache key, use a new path when geometry parameters change"),
  size: vector3.optional().describe("full width, height, and depth in meters"),
  opening_size: vector2.optional().describe("wall opening width and height in meters"),
  opening_center: vector2.optional().describe("wall opening center x and y in local meters"),
  openings: z.array(z.object({ size: vector2, center: vector2 })).min(1).max(16).optional(),
  radius: z.number().positive().optional(),
  bevel: z.number().positive().optional(),
  segments: z.number().int().min(1).max(64).optional().describe("rounded boxes allow 1 to 16, revolved profiles allow 3 to 64"),
  profile: profile2d.optional().describe("simple counter clockwise x,y points for extrusion and sweeps (implicitly closed, do not repeat the first point) or radius,y points for revolution; any scale works, tolerances follow the profile size"),
  depth: z.number().min(0).max(1000).optional(),
  height: z.number().positive().optional(),
  major_radius: z.number().positive().optional(),
  minor_radius: z.number().positive().optional(),
  minor_segments: z.number().int().min(3).max(48).optional(),
  bevel_segments: z.number().int().min(1).max(16).optional(),
  path_points: z.array(vector3).min(2).max(64).optional(),
  loft_profiles: z.array(profile2d).min(2).max(64).optional(),
  sweep_scales: z.array(z.number().positive().max(100)).min(2).max(64).optional(),
  sweep_twists_degrees: z.array(z.number().min(-3600).max(3600)).min(2).max(64).optional(),
  thickness: z.number().positive().optional(),
  border: z.number().positive().optional(),
  inset: z.number().positive().optional(),
  scale_start: z.number().positive().optional(),
  scale_end: z.number().positive().optional(),
  grid_points: z.number().int().min(2).max(256).optional(),
  extent: z.number().positive().max(10000).optional(),
  petal_count: z.number().int().min(3).max(64).optional(),
  petal_segments: z.number().int().min(2).max(32).optional(),
  modifier_pivot: vector3.optional(),
  taper_axis: geometry_axis.optional(),
  taper_start: z.number().positive().max(100).optional(),
  taper_end: z.number().positive().max(100).optional(),
  bend_axis: geometry_axis.optional(),
  bend_radial_axis: geometry_axis.optional(),
  bend_degrees: z.number().min(-360).max(360).optional(),
  mirror_axis: geometry_axis.optional(),
  mirror_plane: z.number().optional(),
  mirror_copy: z.boolean().optional().describe("keep the original plus its reflection; default false reflects in place, without welding or boolean union"),
  shell_thickness: z.number().positive().max(1000).optional(),
  linear_count: z.number().int().min(1).max(128).optional(),
  linear_step: vector3.optional(),
  radial_count: z.number().int().min(1).max(128).optional(),
  radial_axis: geometry_axis.optional(),
  radial_radius: z.number().min(0).max(10000).optional(),
  radial_step_degrees: z.number().min(-360).max(360).optional(),
  uv_projection: z.enum(["planar", "box", "cylindrical"]).optional(),
  uv_axis: geometry_axis.optional(),
  uv_scale: vector2.optional(),
  uv_offset: vector2.optional(),
  uv_split_seams: z.boolean().optional(),
  reuse_existing: z.boolean().optional().describe("load the existing path instead of validating new parameters"),
};

function flatten_engine_points(value)
{
  if (!Array.isArray(value))
  {
    return value;
  }
  return value.flatMap((entry) =>
    Array.isArray(entry) ? entry : [entry]
  );
}

export function engine_mesh_args(args)
{
  // closed outlines are implicit in the engine, a repeated first point used to be appended here
  // and was then rejected as a zero length edge, the engine now strips one if the agent sends it
  const profile = args.profile;
  let loft_profiles = args.loft_profiles;
  let loft_profile_points = args.loft_profile_points;
  if (
    Array.isArray(loft_profiles) &&
    loft_profiles.length > 0 &&
    !loft_profiles.every((entry) => Number.isFinite(entry))
  )
  {
    const flattened = loft_profiles.map((profile) =>
      flatten_engine_points(profile),
    );
    loft_profile_points = flattened[0]?.length
      ? flattened[0].length / 2
      : loft_profile_points;
    loft_profiles = flattened.flat();
  }
  return {
    ...args,
    profile: flatten_engine_points(profile),
    path_points: flatten_engine_points(args.path_points),
    loft_profiles,
    loft_profile_points,
  };
}

function is_convex_counter_clockwise(profile)
{
  if (!Array.isArray(profile) || profile.length < 3)
  {
    return false;
  }
  // tolerance follows the profile size so millimeter scale parts are not read as degenerate
  let extent = 0;
  for (const point of profile)
  {
    for (const other of profile)
    {
      extent = Math.max(extent, Math.abs(point[0] - other[0]), Math.abs(point[1] - other[1]));
    }
  }
  const epsilon = Math.max(extent, 1e-6) * 1e-4;
  const area_epsilon = epsilon * epsilon;
  let winding = 0;
  for (let index = 0; index < profile.length; index++)
  {
    const first = profile[index];
    const second = profile[(index + 1) % profile.length];
    const third = profile[(index + 2) % profile.length];
    const cross =
      (second[0] - first[0]) *
        (third[1] - second[1]) -
      (second[1] - first[1]) *
        (third[0] - second[0]);
    if (Math.abs(cross) <= area_epsilon)
    {
      continue;
    }
    if (cross < 0)
    {
      return false;
    }
    winding++;
  }
  return winding > 0;
}

export function validate_parametric_mesh_args(args)
{
  const size = args.size ?? [1, 1, 1];
  if (args.shape === "rounded_box" || args.shape === "beveled_box")
  {
    const radius = args.shape === "rounded_box"
      ? args.radius
      : args.bevel;
    const maximum_radius = Math.min(...size) * 0.5;
    if (radius !== undefined && radius >= maximum_radius)
    {
      throw new Error("radius must be smaller than half the smallest size component");
    }
  }
  if (args.shape === "rounded_cylinder")
  {
    const radius = args.radius ?? Math.min(size[0], size[2]) * 0.5;
    const height = args.height ?? size[1];
    const bevel =
      args.bevel ??
      Math.min(radius, height * 0.5) * 0.15;
    const segments = args.segments ?? 24;
    if (bevel >= radius || bevel * 2 >= height || segments < 3)
    {
      throw new Error("rounded_cylinder requires bevel below radius and half height, with at least 3 segments");
    }
  }
  if (args.shape === "inset_panel")
  {
    const border = args.border ?? Math.min(size[0], size[1]) * 0.1;
    const bevel = args.bevel ?? Math.min(...size) * 0.08;
    if (border * 2 >= Math.min(size[0], size[1]) || bevel >= Math.min(...size) * 0.5)
    {
      throw new Error("inset_panel border must fit the face and bevel must be below half the smallest size component");
    }
  }
  if (args.shape === "tapered_extrusion" && !is_convex_counter_clockwise(args.profile))
  {
    throw new Error("tapered_extrusion requires a convex counter clockwise profile");
  }
  if (args.shape === "wall_openings")
  {
    if (!args.openings)
    {
      throw new Error("wall_openings requires at least one opening");
    }
    args.opening_count = args.openings.length;
    args.opening_sizes = args.openings.flatMap(
      (opening) => opening.size,
    );
    args.opening_centers = args.openings.flatMap(
      (opening) => opening.center,
    );
  }
  if (args.shape === "loft")
  {
    if (!args.path_points || !args.loft_profiles || args.path_points.length !== args.loft_profiles.length)
    {
      throw new Error("loft requires one profile for every path point");
    }
    const point_count = args.loft_profiles[0].length;
    if (
      args.loft_profiles.some((profile) =>
        profile.length !== point_count,
      )
    )
    {
      throw new Error("all loft profiles must have the same point count");
    }
    args.loft_profile_points = point_count;
  }
  if (args.sweep_scales && args.sweep_scales.length !== args.path_points?.length)
  {
    throw new Error("sweep_scales must match path_points");
  }
  if (args.sweep_twists_degrees && args.sweep_twists_degrees.length !== args.path_points?.length)
  {
    throw new Error("sweep_twists_degrees must match path_points");
  }
  if (args.shape === "rounded_box" && args.segments !== undefined && args.segments > 16)
  {
    throw new Error("rounded_box segments must be between 1 and 16");
  }
  if (args.shape === "revolved_profile" && args.segments !== undefined && args.segments < 3)
  {
    throw new Error("revolved_profile segments must be between 3 and 64");
  }
  if (
    (
      args.shape === "extruded_profile" ||
      args.shape === "revolved_profile" ||
      args.shape === "curved_profile" ||
      args.shape === "tapered_extrusion"
    ) &&
    !args.profile
  )
  {
    throw new Error(`${args.shape} requires a profile`);
  }
  if ((args.shape === "pipe" || args.shape === "curved_profile" || args.shape === "loft") && !args.path_points)
  {
    throw new Error(`${args.shape} requires path_points`);
  }
  if (args.shape === "capsule" && args.segments !== undefined && (args.segments < 4 || args.segments > 48))
  {
    throw new Error("capsule segments must be between 4 and 48");
  }
  if (
    (args.shape === "pipe" || args.shape === "curved_profile") &&
    args.segments !== undefined &&
    (args.segments < 3 || args.segments > 32)
  )
  {
    throw new Error("sweep segments must be between 3 and 32");
  }
  if ((args.linear_count ?? 1) > 1 && !args.linear_step)
  {
    throw new Error("linear_count greater than one requires linear_step");
  }
  if (
    args.bend_degrees !== undefined &&
    args.bend_axis &&
    args.bend_radial_axis &&
    args.bend_axis === args.bend_radial_axis
  )
  {
    throw new Error("bend_axis and bend_radial_axis must differ");
  }
  if (
    args.uv_scale?.some((value) =>
      value === 0,
    )
  )
  {
    throw new Error("uv_scale components cannot be zero");
  }
}

register_local_tool(
  "mesh_geometry_capabilities",
  {
    title: "mesh geometry capabilities",
    description: "Report procedural geometry, modifier, UV, opening, material, collision, and boolean capabilities with honest availability status.",
    inputSchema: {},
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async () => tool_result({
    ok: true,
    generators: parametric_shape.options,
    modifiers: ["taper", "bend", "mirror", "shell", "linear_array", "radial_array"],
    uv_projection: ["planar", "box", "cylindrical"],
    uv_seam_splitting: ["box"],
    openings: {
      available: true,
      generators: ["wall_opening", "wall_openings"],
      watertight_parts: true,
    },
    profiles: {
      concave_extrusion: true,
      arbitrary_holes: false,
      variable_loft: true,
      variable_sweep_scale: true,
      variable_sweep_twist: true,
    },
    material_assignment: {
      per_compound_part: true,
      generated_face_slots: false,
    },
    collision: {
      generated_mesh: true,
      generated_convex: true,
      tool: "mesh_physics_bind",
    },
    booleans: {
      union: {
        available: false,
        alternative: "compound_create",
      },
      subtract: {
        available: false,
        alternative: "wall_opening",
      },
      intersect: {
        available: false,
      },
    },
  }),
);

register_local_tool(
  "mesh_generate",
  {
    title: "mesh generate",
    description: "Generate, modify, save, and cache one bounded procedural mesh. Includes boxes, planes, spheres, ellipsoids, hemispheres, cylinders, cones, frustums, arcs, sectors, disks, rings, tubes, architectural openings, profiles, lofts and sweeps, shell, arrays, deformations, and UV projection.",
    inputSchema: parametric_mesh_args,
    annotations: edit_tool,
    outputSchema: output_schemas.parametric_mesh,
  },
  async (args) =>
  {
    try
    {
      validate_parametric_mesh_args(args);
    }
    catch (error)
    {
      return tool_result(structured_error(error.message, { code: "invalid_arguments" }));
    }

    return tool_result(await send_engine_command("mesh_generate", engine_mesh_args(args)));
  },
);

register_local_tool(
  "mesh_generate_batch",
  {
    title: "mesh generate batch",
    description: "Generate, save, and cache up to 32 parametric meshes in one native engine request.",
    inputSchema: {
      items: z.array(z.object(parametric_mesh_args)).min(1).max(32),
    },
    outputSchema: output_schemas.parametric_mesh_batch,
    annotations: edit_tool,
  },
  async ({ items }) =>
  {
    try
    {
      for (const item of items)
      {
        validate_parametric_mesh_args(item);
      }
    }
    catch (error)
    {
      return tool_result(structured_error(error.message, { code: "invalid_arguments" }));
    }

    const args = { count: items.length };
    for (const [index, item] of items.entries())
    {
      for (const [key, value] of Object.entries(engine_mesh_args(item)))
      {
        if (value !== undefined && value !== null)
          args[`item_${index}_${key}`] = value;
      }
    }
    const result = await send_engine_command("mesh_generate_batch", args);
    if (result.ok)
    {
      const generated_items =
        result.generated ??
        result.resources ??
        [];
      result.asset_registrations = [];
      for (
        let index = 0;
        index < items.length;
        index++
      )
      {
        const constrained_item =
          constrain_generated_resources(
            "mesh_generate",
            items[index],
            (await acquire_resource_directory()) ??
              world_resource_directory(),
          );
        const registration =
          await auto_register_world_asset(
            project_root,
            await acquire_resource_directory(),
            "mesh_generate",
            constrained_item,
            generated_items[index] ?? {
              ok: true,
              resource: {
                path: constrained_item.path,
              },
            },
          );
        if (registration)
        {
          result.asset_registrations.push(registration);
        }
      }
    }
    return tool_result(result);
  },
);

register_tool(
  "mesh_raw_create",
  "Create, save, and cache an immutable mesh from explicit vertex and index data. Intended for focused reusable asset authoring.",
  {
    path: z.string().optional(),
    name: z.string().optional(),
    positions: z.union([z.array(z.number()).min(9), z.array(vector3).min(3)]),
    indices: z.array(z.number().int().min(0)).min(3),
    normals: z.union([z.array(z.number()), z.array(vector3)]).optional(),
    uv0: z.union([z.array(z.number()), z.array(vector2)]).optional(),
  },
  "mesh_raw_create",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.parametric_mesh,
  },
);

register_tool(
  "mesh_raw_get",
  "Read explicit vertex, index, normal, UV, and tangent data from a cached or file-backed reusable mesh.",
  {
    path: z.string().optional(),
    name: z.string().optional(),
    sub_mesh: z.number().int().min(0).optional(),
    max_vertices: z.number().int().min(1).max(25000).optional(),
    max_indices: z.number().int().min(3).max(75000).optional(),
  },
  "mesh_raw_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.generic,
  },
);

register_tool(
  "render_set_mesh",
  "Assign a cached or file-backed mesh to an entity render component. The render component is created when absent. Supports generated meshes and imported meshes with a sub-mesh index.",
  {
    id: z.string(),
    mesh: z.string(),
    sub_mesh_index: z.number().int().min(0).optional(),
    material: z.string().optional(),
  },
  "render_set_mesh",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.render_set_mesh,
  },
);

export async function bind_mesh_physics(args)
{
    const render = await send_engine_command(
      "render_set_mesh",
      {
        id: args.id,
        mesh: args.mesh,
        material: args.material,
      },
    );
    if (!render.ok)
    {
      return render;
    }
    const has_physics =
      render.entity?.components?.includes("physics") ??
      false;
    if (!has_physics)
    {
      const added = await send_engine_command("entity_add_component", { id: args.id, type: "physics" });
      if (!added.ok)
      {
        return added;
      }
    }
    const properties = [
      ["body_type", args.body_type ?? "mesh_convex"],
      ["static", args.static ?? true],
      ["kinematic", args.kinematic ?? false],
      ["mass", args.mass ?? 1],
      ["friction", args.friction ?? 0.5],
      ["restitution", args.restitution ?? 0],
    ];
    const physics_args = {
      id: args.id,
      type: "physics",
      count: properties.length,
    };
    for (
      let index = 0;
      index < properties.length;
      index++
    )
    {
      physics_args[`property_${index}`] = properties[index][0];
      physics_args[`value_${index}`] = properties[index][1];
    }
    const physics = await send_engine_command("component_set_batch", physics_args);
    return {
      ...physics,
      render,
    };
}

register_local_tool(
  "mesh_physics_bind",
  {
    title: "mesh physics bind",
    description: "Assign a generated or imported mesh and bind static convex collision by default in one edit operation.",
    inputSchema: {
      id: z.string(),
      mesh: z.string(),
      material: z.string().optional(),
      body_type: z.enum(["mesh", "mesh_convex"]).optional(),
      static: z.boolean().optional(),
      kinematic: z.boolean().optional(),
      mass: z.number().positive().optional(),
      friction: z.number().min(0).optional(),
      restitution: z.number().min(0).max(1).optional(),
    },
    annotations: edit_tool,
    outputSchema: output_schemas.generic,
  },
  async (args) => tool_result(await bind_mesh_physics(args)),
);
