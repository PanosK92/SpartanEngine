/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// one command from the agent, corrected, routed and answered here or by the engine

import path from "node:path";
import { get_project_root } from "../../shared_codebase.mjs";
import { constrain_generated_resources, generated_resource_command } from "../../world_resources.mjs";
import { assistant_resource_directory, resource_writing_commands, route_revision_resource_paths } from "../resources.mjs";
import { resolve_command } from "./arguments.mjs";
import { entity_commands } from "./entities.mjs";
import { knowledge_commands } from "./knowledge.mjs";
import { library_commands } from "./library.mjs";
import { local_commands } from "./local.mjs";
import { material_commands } from "./materials.mjs";
import { mesh_commands } from "./meshes.mjs";
import { planning_commands } from "./planning.mjs";
import { task_commands } from "./tasks.mjs";
import { view_commands } from "./views.mjs";

const revision_blocked_commands = new Set([
  "world_asset_load",
  "world_asset_fork",
  "world_material_fork",
  "world_material_publish",
  "mesh_doctor_apply",
  "mesh_doctor_restore",
  "execute_lua",
]);

const handlers = {
  ...library_commands,
  ...knowledge_commands,
  ...planning_commands,
  ...material_commands,
  ...entity_commands,
  ...mesh_commands,
  ...view_commands,
};

// sends generated files to the library, and those of a revision to its candidate folder
async function route_resources(request)
{
  const { context, command } = request;
  // the library is shared across worlds, so a generated resource has somewhere to go whether or not a world
  // is open. this used to refuse the command instead of resolving the directory
  if (generated_resource_command(command) && !context.resource_directory)
    {
      await assistant_resource_directory(context);
    }
  request.args = constrain_generated_resources(command, request.args, context.resource_directory ?? "");
  if (
      context.asset_revision?.candidate_path &&
      (
        generated_resource_command(command) || resource_writing_commands.has(command)
      )
    )
    {
      request.args = route_revision_resource_paths(
        request.args,
        path.posix.dirname(context.asset_revision.candidate_path),
      );
    }
  if (
      context.asset_revision?.candidate_path &&
      (
        command === "material_set_property" || command === "material_set_texture"
      )
    )
    {
      const candidate_root = path.posix.dirname(context.asset_revision.candidate_path);
      const material_path = String(request.args.path ?? "").replaceAll("\\", "/");
      if (!material_path.startsWith(`${candidate_root}/`))
      {
        return { ok: false, error: "asset revisions can mutate only candidate material paths" };
      }
    }
  request.catalog_directory = await assistant_resource_directory(context);
  request.catalog_root = get_project_root();
  request.catalog_send = (name, value) => context.run.tool(name, value, 60000);
  if (context.asset_revision?.asset_id && revision_blocked_commands.has(command))
    {
      return { ok: false, error: "this command is blocked while editing a copy-on-write asset revision candidate" };
    }
}

export async function dispatch_assistant_command(context, command, args)
{
  const request = { context, run: context.run, command, args, dispatch: dispatch_assistant_command };
  const refusal = resolve_command(request);
  if (refusal)
  {
    return refusal;
  }

  const answer = await local_commands[request.command]?.(request) ?? await task_commands[request.command]?.(request);
  if (answer)
  {
    return answer;
  }

  const blocked = await route_resources(request);
  if (blocked)
  {
    return blocked;
  }

  const result = await handlers[request.command]?.(request);
  return result ?? context.run.tool(request.command, request.args, 60000);
}
