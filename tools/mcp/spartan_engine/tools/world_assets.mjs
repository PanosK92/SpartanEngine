/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { acquire_resource_directory, send_engine_command } from "../core/engine_session.mjs";
import { destructive_tool, edit_tool, read_only, register_local_tool, tool_result } from "../core/registry.mjs";
import { project_root } from "../project_paths.mjs";
import { output_schemas, structured_error } from "../schemas.mjs";
import { world_asset_candidate_apply, world_asset_candidate_discard, world_asset_candidate_status, world_asset_fork, world_asset_inspect, world_asset_load, world_asset_register, world_asset_search, world_material_fork, world_material_inspect, world_material_publish } from "../world_asset_catalog.mjs";

async function catalog_tool_result(operation)
{
  try
  {
    return tool_result(await operation);
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, { code: "asset_catalog_error", retryable: false }));
  }
}

const world_asset_identity_schema = {
  asset_id: z.string().optional(),
  id: z.string().optional(),
};
const world_asset_register_schema = {
  type: z.enum(["mesh", "material", "prefab", "texture"]),
  name: z.string().min(1),
  asset_id: z.string().optional(),
  path: z.string(),
  thumbnail_path: z.string().nullable().optional(),
  aliases: z.array(z.string()).optional(),
  tags: z.array(z.string()).optional(),
  constraints: z.record(z.string(), z.any()).optional(),
  source: z.any().optional(),
  quality_score: z.number().min(0).max(100).optional(),
  verified: z.boolean().optional(),
  checks: z.record(z.string(), z.boolean()).optional(),
  required_checks: z.array(z.string()).optional(),
  notes: z.string().optional(),
};

register_local_tool(
  "world_asset_search",
  {
    description: "Search the shared project asset catalog by semantic name, aliases, tags, type, dimensions, style, and material constraints.",
    inputSchema: {
      query: z.string().optional(),
      type: z.enum(["mesh", "material", "prefab", "texture"]).optional(),
      tags: z.array(z.string()).optional(),
      style: z.array(z.string()).optional(),
      materials: z.array(z.string()).optional(),
      dimensions: z.record(z.string(), z.any()).optional(),
      limit: z.number().int().min(1).max(100).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(world_asset_search(project_root, await acquire_resource_directory(), args)),
);

register_local_tool(
  "world_asset_inspect",
  {
    description: "Inspect one reusable world asset and its current metadata, paths, dependencies, and quality.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(world_asset_inspect(project_root, await acquire_resource_directory(), args)),
);

register_local_tool(
  "world_asset_register",
  {
    description: "Atomically create or replace a reusable world asset and its semantic metadata at stable shared project paths.",
    inputSchema: world_asset_register_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(world_asset_register(project_root, await acquire_resource_directory(), args)),
);

register_local_tool(
  "world_asset_fork",
  {
    description: "Fork the current asset into an editable source draft without changing the cataloged asset.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(world_asset_fork(project_root, await acquire_resource_directory(), args)),
);

register_local_tool(
  "world_asset_load",
  {
    description: "Load the current cataloged asset into the engine, instantiating prefabs when applicable.",
    inputSchema: {
      ...world_asset_identity_schema,
      parent_id: z.string().optional(),
      name: z.string().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_load(project_root, await acquire_resource_directory(), args, send_engine_command),
  ),
);

register_local_tool(
  "world_asset_revision_status",
  {
    description:
      "Read the persistent revision candidate for one registered asset without changing either copy.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_asset_candidate_status(project_root, await acquire_resource_directory(), args),
  ),
);

register_local_tool(
  "world_asset_revision_preview",
  {
    description:
      "Load and preview a persistent revision candidate without changing the registered asset.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    (async () =>
    {
      const status = await world_asset_candidate_status(project_root, await acquire_resource_directory(), args);
      if (!status.ok || !status.candidate_active)
      {
        return {
          ...status,
          ok: false,
          error:
            status.error ??
            "asset has no pending revision candidate",
        };
      }
      const asset_id = status.base_asset_id;
      const type = status.candidate?.candidate_catalog_asset?.type;
      if (type === "material" || type === "texture")
      {
        const preview = await send_engine_command("mesh_doctor_select", { path: status.candidate_path });
        return {
          ...status,
          ok: preview.ok,
          preview,
        };
      }
      const created = await send_engine_command(
        "entity_create_empty",
        {
          name: `${asset_id}_candidate_preview`,
          active: false,
          transient: true,
          tags: ["revision_candidate_preview"],
        },
      );
      if (!created.ok)
      {
        return created;
      }
      const loaded = type === "mesh"
        ? await send_engine_command("render_set_mesh", { id: created.entity.id, mesh: status.candidate_path })
        : await send_engine_command(
            "prefab_load",
            {
              path: status.candidate_path,
              parent_id: created.entity.id,
              name: `${asset_id}_candidate_preview`,
            },
          );
      if (!loaded.ok)
      {
        return loaded;
      }
      const preview = await send_engine_command("mesh_doctor_preview_entity", { id: created.entity.id });
      return {
        ...status,
        ok: preview.ok,
        preview,
        preview_entity_id: created.entity.id,
      };
    })(),
  ),
);

register_local_tool(
  "world_asset_revision_apply",
  {
    description:
      "Atomically replace a registered asset with its reviewed candidate. Requires the current generation and explicit confirmation.",
    inputSchema: {
      ...world_asset_identity_schema,
      generation: z.number().int().min(1),
      confirm: z.literal(true),
    },
    outputSchema: output_schemas.generic,
    annotations: destructive_tool,
  },
  async (args) => catalog_tool_result(
    (async () =>
    {
      const result = await world_asset_candidate_apply(project_root, await acquire_resource_directory(), args);
      if (result.ok)
      {
        result.mesh_doctor = await send_engine_command("mesh_doctor_select", { asset_id: result.asset.id });
      }
      return result;
    })(),
  ),
);

register_local_tool(
  "world_asset_revision_discard",
  {
    description:
      "Delete only a pending revision candidate and keep the registered asset unchanged. Requires the current generation and explicit confirmation.",
    inputSchema: {
      ...world_asset_identity_schema,
      generation: z.number().int().min(1),
      confirm: z.literal(true),
    },
    outputSchema: output_schemas.generic,
    annotations: destructive_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_candidate_discard(project_root, await acquire_resource_directory(), args),
  ),
);

register_local_tool(
  "world_material_inspect",
  {
    description: "Inspect a cataloged material and its live native material properties and texture slots.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_material_inspect(project_root, await acquire_resource_directory(), args, send_engine_command),
  ),
);

register_local_tool(
  "world_material_fork",
  {
    description: "Fork a cataloged material into editable source JSON without mutating its current XML.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_material_fork(project_root, await acquire_resource_directory(), args, send_engine_command),
  ),
);

register_local_tool(
  "world_material_publish",
  {
    description: "Publish editable material source JSON through native material commands and replace the current catalog asset.",
    inputSchema: {
      ...world_asset_identity_schema,
      source: z.record(z.string(), z.any()).optional(),
      draft_path: z.string().optional(),
      properties: z.record(z.string(), z.number()).optional(),
      textures: z.record(z.string(), z.any()).optional(),
      quality_score: z.number().min(0).max(100).optional(),
      verified: z.boolean().optional(),
      checks: z.record(z.string(), z.boolean()).optional(),
      required_checks: z.array(z.string()).optional(),
      notes: z.string().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_material_publish(project_root, await acquire_resource_directory(), args, send_engine_command),
  ),
);
