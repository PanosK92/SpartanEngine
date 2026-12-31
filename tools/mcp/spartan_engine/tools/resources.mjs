/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { destructive_tool, edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";

const resource_type = z.enum(["all", "unknown", "texture", "audio", "material", "mesh", "cubemap", "animation", "font", "shader"]);

register_tool(
  "resource_list",
  "List cached engine resources by type, including names, paths, states, and flags.",
  {
    type: resource_type.optional(),
    limit: z.number().int().min(1).max(5000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "resource_list",
  { annotations: read_only, outputSchema: output_schemas.resource_list },
);

register_tool(
  "resource_load",
  "Load a resource into the cache by type and path.",
  {
    type: z.enum(["texture", "material", "mesh", "animation"]),
    path: z.string(),
    flags: z.number().int().min(0).optional(),
  },
  "resource_load",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  "resource_reload",
  "Reload a cached resource by name or path.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
  },
  "resource_reload",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  "resource_save",
  "Save a cached resource to its current path or a new save_path.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
    save_path: z.string().optional(),
  },
  "resource_save",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  "resource_remove",
  "Remove a cached resource by name or path. Set delete_file to also delete files inside cache/mcp/blockout.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
    delete_file: z.boolean().optional(),
  },
  "resource_remove",
  { annotations: destructive_tool, outputSchema: output_schemas.resource_receipt },
);
