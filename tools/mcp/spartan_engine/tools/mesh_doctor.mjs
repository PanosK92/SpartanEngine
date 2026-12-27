/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { destructive_tool, edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";

register_tool(
  "mesh_doctor_open",
  "Show or hide the Mesh Doctor window. Opening it for the first time starts the scan.",
  {
    visible: z.boolean().optional(),
  },
  "mesh_doctor_open",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_status",
  "Progress of the running scan or write job, the mesh on show, its original and optimized counts, and how far the surface moved.",
  {},
  "mesh_doctor_status",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_scan",
  "Scan every mesh and model of the project in the background and work out how many triangles each could lose without a visible change. Poll mesh_doctor_status until checked is true, then call mesh_doctor_list. Only new and changed files take time after the first scan.",
  {
    stop: z.boolean().optional().describe("stop the running job instead"),
  },
  "mesh_doctor_scan",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_list",
  "List scanned meshes, the ones with the most triangles to lose first. density 1 is what the size needs, 10 is ten times more.",
  {
    query: z.string().optional().describe("part of the path"),
    verdict: z.enum(["unchecked", "healthy", "heavy", "critical", "treated", "locked"]).optional(),
    sort: z.enum(["can_go", "triangles", "density", "size"]).optional(),
    offset: z.number().int().min(0).optional(),
    limit: z.number().int().min(1).max(500).optional(),
  },
  "mesh_doctor_list",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_select",
  "Open a mesh, model, prefab or material in Mesh Doctor by path, catalog asset id or name. A mesh is shown next to its optimized version, nothing is written.",
  {
    path: z.string().optional(),
    asset_id: z.string().optional(),
    id: z.string().optional(),
    name: z.string().optional(),
  },
  "mesh_doctor_select",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_preview_entity",
  "Preview an isolated entity hierarchy in Mesh Doctor without changing the main viewport.",
  {
    id: z.union([z.string(), z.number().int()]),
  },
  "mesh_doctor_preview_entity",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_set_view",
  "Set the camera, what Mesh Doctor shows, how it shows it, and how strong the optimization is.",
  {
    view: z.enum(["perspective", "front", "back", "left", "right", "top", "bottom"]).optional(),
    yaw: z.number().optional(),
    pitch: z.number().min(-1.45).max(1.45).optional(),
    zoom: z.number().min(0.3).max(40).optional().describe("above 1 goes closer, use 4 to 12 with show original and then optimized to judge small details, compare puts them side by side and has a gap in the middle"),
    focus_x: z.number().min(-4).max(4).optional().describe("what the zoom goes towards, 0 is the middle of the picture at zoom 1 and 1 is half the shorter side of the picture to the right"),
    focus_y: z.number().min(-4).max(4).optional().describe("same, upwards"),
    show: z.enum(["compare", "original", "optimized"]).optional().describe("compare puts the original on the left and the light version on the right"),
    look: z.enum(["clay", "wireframe", "shape_change", "uv_grid"]).optional().describe("shape_change colors the surface from blue, did not move, to red, moved as far as the limit"),
    strength: z.number().min(0.1).max(20).optional().describe("1 is the default limit for the size of the mesh, 2 lets the surface move twice as far"),
  },
  "mesh_doctor_set_view",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_screenshot",
  "Save a picture of the mesh on show, without touching the main viewport. Takes the same view, show and look options as mesh_doctor_set_view.",
  {
    path: z.string().optional().describe("file name only, it is written to the asset library's thumbnails folder"),
    width: z.number().int().min(128).max(2048).optional(),
    height: z.number().int().min(128).max(2048).optional(),
    backdrop: z.enum(["sky", "charcoal", "slate", "paper"]).optional(),
    view: z.enum(["perspective", "front", "back", "left", "right", "top", "bottom"]).optional(),
    yaw: z.number().optional(),
    pitch: z.number().min(-1.45).max(1.45).optional(),
    zoom: z.number().min(0.3).max(40).optional().describe("above 1 goes closer, use 4 to 12 with show original and then optimized to judge small details, compare puts them side by side and has a gap in the middle"),
    focus_x: z.number().min(-4).max(4).optional().describe("what the zoom goes towards, 0 is the middle of the picture at zoom 1 and 1 is half the shorter side of the picture to the right"),
    focus_y: z.number().min(-4).max(4).optional().describe("same, upwards"),
    show: z.enum(["compare", "original", "optimized"]).optional().describe("compare puts the original on the left and the light version on the right"),
    look: z.enum(["clay", "wireframe", "shape_change", "uv_grid"]).optional().describe("shape_change colors the surface from blue, did not move, to red, moved as far as the limit"),
    strength: z.number().min(0.1).max(20).optional().describe("1 is the default limit for the size of the mesh, 2 lets the surface move twice as far"),
  },
  "mesh_doctor_screenshot",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_apply",
  "Write the optimized version over the given mesh files in the background. Originals are kept and mesh_doctor_restore brings them back. Look at compare and shape_change pictures first.",
  {
    paths: z.array(z.string()).optional().describe("mesh or model files, relative to the binaries folder as mesh_doctor_list returns them"),
    verdict: z.enum(["healthy", "heavy", "critical", "treated"]).optional().describe("instead of paths, every scanned file with this verdict"),
    strength: z.number().min(0.1).max(20).optional(),
    confirm: z.literal(true),
  },
  "mesh_doctor_apply",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_restore",
  "Put the kept originals of optimized meshes back, byte for byte.",
  {
    paths: z.array(z.string()).optional().describe("mesh or model files, relative to the binaries folder as mesh_doctor_list returns them"),
    verdict: z.enum(["healthy", "heavy", "critical", "treated"]).optional().describe("instead of paths, every scanned file with this verdict"),
    confirm: z.literal(true),
  },
  "mesh_doctor_restore",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  "mesh_doctor_textures",
  "List textures larger than 4k and exact copies. The first call reads every texture in the background, ask again once mesh_doctor_status shows no job.",
  {
    all: z.boolean().optional().describe("include textures without an issue"),
    limit: z.number().int().min(1).max(500).optional(),
    rescan: z.boolean().optional(),
  },
  "mesh_doctor_textures",
  { annotations: read_only, outputSchema: output_schemas.generic },
);
