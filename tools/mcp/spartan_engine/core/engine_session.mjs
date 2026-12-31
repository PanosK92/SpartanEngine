/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the connection to the engine. which instance a call talks to, and where that instance keeps generated resources

import { AsyncLocalStorage } from "node:async_hooks";
import { EngineClient } from "../engine_client.mjs";
import { project_root } from "../project_paths.mjs";
import { auto_register_world_asset, resolve_world_resource_directory } from "../world_asset_catalog.mjs";
import { constrain_generated_resources, generated_resource_command, world_resource_directory } from "../world_resources.mjs";
import { engine_host, engine_port, engine_timeout_ms } from "./options.mjs";

export const engine = new EngineClient({
  host: engine_host,
  port: engine_port,
  timeout_ms: engine_timeout_ms,
  source: "server",
});

// a tool call with target_port talks to that instance without moving the shared target other chats use
const call_target = new AsyncLocalStorage();
const target_clients = new Map();

let prepare_target = async () => {};

// runs before every command to the shared target, the headless tools use it to adopt an instance that outlived a restart
export function set_target_preparation(prepare)
{
  prepare_target = prepare;
}

function scoped_target()
{
  const store = call_target.getStore();
  return store && store.port !== engine.port ? store : null;
}

export function current_engine()
{
  return scoped_target()?.client ?? engine;
}

function target_client(port)
{
  let client = target_clients.get(port);
  if (!client)
  {
    client = new EngineClient({
      host: engine_host,
      port,
      timeout_ms: engine_timeout_ms,
      source: "server",
    });
    target_clients.set(port, client);
  }
  return client;
}

export function run_on_target(port, operation)
{
  if (port === undefined || port === null)
  {
    return operation();
  }
  return call_target.run({ port, client: target_client(port), resource_directory: null }, operation);
}

// commands that write a file worth listing in the world asset catalog
const asset_commands = new Set([
  "mesh_generate",
  "mesh_raw_create",
  "material_create",
  "material_semantic_create",
  "prefab_save",
  "texture_generate",
]);

let active_resource_directory = null;
// bumped whenever the loaded world changes, a lookup that was already in flight answers for the world that
// was loaded when it started and must not install itself over the newer one
let resource_directory_generation = 0;
let resource_directory_lookup = null;

// concurrent commands share one lookup instead of each asking the engine, and the caller uses the value it
// awaited rather than re-reading the shared one, which a world change could have cleared in the meantime
export async function acquire_resource_directory()
{
  const scoped = scoped_target();
  if (scoped)
  {
    scoped.resource_directory ??= await resolve_active_resource_directory();
    return scoped.resource_directory;
  }

  if (active_resource_directory)
  {
    return active_resource_directory;
  }

  if (!resource_directory_lookup)
  {
    const generation = resource_directory_generation;
    resource_directory_lookup = resolve_active_resource_directory()
      .then((resolved) =>
      {
        if (generation === resource_directory_generation)
        {
          active_resource_directory = resolved;
        }
        return resolved;
      })
      .finally(() =>
      {
        resource_directory_lookup = null;
      });
  }

  return resource_directory_lookup;
}

async function resolve_active_resource_directory(world = null)
{
  return resolve_world_resource_directory(
    async (command, args) =>
    {
      return current_engine().command(command, args, engine_timeout_ms);
    },
    world,
  );
}

export async function send_engine_command(command, args = {})
{
  if (!scoped_target())
  {
    await prepare_target();
  }
  let path_rewrite = null;
  if (generated_resource_command(command))
  {
    const directory =
      (await acquire_resource_directory()) ??
      world_resource_directory();
    const requested_path = args.path;
    args = constrain_generated_resources(command, args, directory);
    if (typeof requested_path === "string" && requested_path && args.path !== requested_path.replaceAll("\\", "/"))
    {
      path_rewrite = {
        requested: requested_path,
        written: args.path,
        reason: `generated resources live in the shared ${world_resource_directory()} library, use the written path in later calls`,
      };
    }
  }
  const result = await current_engine().command(command, args, engine_timeout_ms);
  if (path_rewrite && result && typeof result === "object")
  {
    result.path_rewritten = path_rewrite;
  }
  const scoped = scoped_target();
  if (scoped)
  {
    if (command === "world_load" || command === "world_new")
    {
      scoped.resource_directory = null;
    }
  }
  else if (command === "world_summary" && result.ok)
  {
    active_resource_directory = await resolve_active_resource_directory(result);
    resource_directory_generation++;
  }
  else if (command === "context_snapshot" && result.world)
  {
    active_resource_directory = await resolve_active_resource_directory(result.world);
    resource_directory_generation++;
  }
  else if (command === "world_load" || command === "world_new")
  {
    active_resource_directory = null;
    resource_directory_generation++;
  }
  if (result.ok && asset_commands.has(command))
  {
    result.asset_registration =
      await auto_register_world_asset(project_root, await acquire_resource_directory(), command, args, result);
  }
  return result;
}

export function set_engine_target(port)
{
  engine.close();
  engine.port = port;
  active_resource_directory = null;
  resource_directory_generation++;
}

export function close_all_clients()
{
  engine.close();
  for (const client of target_clients.values())
  {
    client.close();
  }
}
