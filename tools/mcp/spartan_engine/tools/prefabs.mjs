/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";

register_tool(
  "prefab_types",
  "List registered code prefab type names.",
  {},
  "prefab_types",
  { annotations: read_only, outputSchema: output_schemas.prefab_types },
);

register_tool(
  "prefab_save",
  "Save an entity hierarchy under cache/mcp/blockout/prefabs in edit mode.",
  {
    id: z.string(),
    path: z.string(),
  },
  "prefab_save",
  { annotations: edit_tool, outputSchema: output_schemas.prefab_receipt },
);

register_tool(
  "entity_make_game_ready",
  "Bake every part under an entity that shares a material into one mesh, leaving one render entity per material. Runs automatically when a focused asset is saved, so call it directly only for an entity that represents a single object and was not built through the focused asset flow. Reports what merged and what it left alone, with the reason.",
  {
    id: z.string(),
    path: z.string().optional(),
  },
  "entity_make_game_ready",
  { annotations: edit_tool },
);

register_tool(
  "prefab_load",
  "Load a .prefab file into an existing parent entity or a new root entity in edit mode.",
  {
    path: z.string(),
    parent_id: z.string().optional(),
    name: z.string().optional(),
  },
  "prefab_load",
  { annotations: edit_tool, outputSchema: output_schemas.prefab_receipt },
);
