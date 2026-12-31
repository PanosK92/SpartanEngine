/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the Cursor agent, kept between runs, and the one tool it drives the engine with

import { createRequire } from "node:module";
import path from "node:path";
import { project_selected } from "../project_paths.mjs";
import { get_project_root } from "../shared_codebase.mjs";
import { dispatch_assistant_command } from "./commands/dispatch.mjs";
import { focused_command_timeout, is_engine_bridge_failure } from "./limits.mjs";
import { save_asset_progress, track_owned_resource_paths } from "./resources.mjs";
import { shared } from "./shared.mjs";

export const { Agent, Cursor, CursorAgentError } = createRequire(import.meta.url)("@cursor/sdk");
const engine_root_directory = path.resolve(import.meta.dirname, "..");

let cached_agent = null;
let cached_agent_key = "";

const spartan_engine_command_tool = {
  description: [
    "Execute one Spartan Engine command against the live editor.",
    "This bridge supports native commands and composite helpers.",
    "Local helpers include resource_read, prefab_create, async_task_start, async_task_get, and async_task_list.",
    "resource_read accepts exactly one material name or path, or a resource list query; empty arguments list all resources.",
    "async_task_start accepts tool and optional args, then returns an id for async_task_get polling.",
    "Use this as the primary tool for all scene reads and edits.",
    "Input command examples include context_snapshot, entity_find, entity_create_empty, entity_create_primitive_batch, entity_create_light_batch, mesh_generate, material_create, component_set_batch, screenshot_take, and viewport_frame.",
  ].join(" "),
  inputSchema: {
    type: "object",
    properties: { command: { type: "string" }, arguments: { type: "object", additionalProperties: true } },
    required: ["command"],
    additionalProperties: false,
  },
  execute: async (args) =>
  {
    if (!shared.context)
    {
      return { ok: false, error: "no active Spartan assistant run" };
    }
    const command = String(args.command ?? "").trim();
    if (!command)
    {
      return { ok: false, error: "command is required" };
    }
    const command_arguments =
      args.arguments && typeof args.arguments === "object" && !Array.isArray(args.arguments) ? args.arguments : {};
    const assistant_context = shared.context;
    if (
      assistant_context.focused_asset_run &&
      (
        assistant_context.construction_gate_closed || Date.now() >= assistant_context.focused_construction_deadline_at
      )
    )
    {
      assistant_context.construction_gate_closed = true;
      return {
        ok: false,
        error: "focused asset construction is closed",
        code: "focused_construction_closed",
        retryable: false,
      };
    }
    if (assistant_context.bridge_failure)
    {
      return {
        ok: false,
        error: assistant_context.bridge_failure,
        code: "engine_bridge_unhealthy",
        retryable: false,
        suggested_action: "restart the engine before starting another assistant run",
      };
    }
    const previous_command = shared.command_queue;
    let release_command;
    shared.command_queue = new Promise(
      (resolve) =>
      {
        release_command = resolve;
      },
    );
    await previous_command;
    if (
      assistant_context.focused_asset_run &&
      (
        assistant_context.construction_gate_closed || Date.now() >= assistant_context.focused_construction_deadline_at
      )
    )
    {
      assistant_context.construction_gate_closed = true;
      release_command();
      return {
        ok: false,
        error: "focused asset construction is closed",
        code: "focused_construction_closed",
        retryable: false,
      };
    }
    if (assistant_context.bridge_failure)
    {
      release_command();
      return {
        ok: false,
        error: assistant_context.bridge_failure,
        code: "engine_bridge_unhealthy",
        retryable: false,
        suggested_action: "restart the engine before starting another assistant run",
      };
    }
    try
    {
      const dispatch_context =
        assistant_context.focused_asset_run
          ? new Proxy(
              assistant_context,
              {
                get(target, property, receiver)
                {
                  if (property !== "run")
                  {
                    return Reflect.get(target, property, receiver);
                  }
                  return new Proxy(
                    target.run,
                    {
                      get(run_target, run_property)
                      {
                        if (run_property !== "tool")
                        {
                          const value = run_target[run_property];
                          return typeof value === "function" ? value.bind(run_target) : value;
                        }
                        return (
                          command_name,
                          command_args,
                          requested_timeout = 60000,
                        ) => run_target.tool(
                          command_name,
                          command_args,
                          focused_command_timeout(
                            target,
                            Math.min(
                              requested_timeout,
                              Math.max(1, target.focused_construction_deadline_at - Date.now()),
                            ),
                          ),
                        );
                      },
                    },
                  );
                },
              },
            )
          : assistant_context;
      const result = await dispatch_assistant_command(dispatch_context, command, command_arguments);
      if (is_engine_bridge_failure(result))
      {
        assistant_context.bridge_failure = `engine bridge became unresponsive during ${command}`;
        assistant_context.cancel_on_bridge_failure?.(assistant_context.bridge_failure);
        return {
          ...result,
          retryable: false,
          suggested_action: "restart the engine before starting another assistant run",
        };
      }
      track_owned_resource_paths(assistant_context, command, command_arguments, result);
      await save_asset_progress(assistant_context, command, result);
      return result;
    }
    finally
    {
      release_command();
    }
  },
};

export async function list_models(api_key)
{
  if (!api_key)
  {
    return { ok: false, text: "Cursor API key is missing." };
  }

  try
  {
    const models = await Cursor.models.list({ apiKey: api_key });
    const lines = ["auto\tAuto"];
    for (const model of models)
    {
      lines.push(`${model.id}\t${model.displayName ?? model.id}`);
    }

    return { ok: true, text: lines.join("\n") };
  }
  catch (error)
  {
    return { ok: false, text: `Cursor model list failed: ${error.message}` };
  }
}

export async function dispose_cached_agent()
{
  const agent = cached_agent;
  cached_agent = null;
  cached_agent_key = "";
  if (!agent)
  {
    return;
  }

  if (agent?.[Symbol.asyncDispose])
  {
    await agent[Symbol.asyncDispose]();
  }
  else if (agent?.close)
  {
    await agent.close();
  }
}

function agent_key(api_key, model_id, engine_host, engine_port)
{
  return JSON.stringify({ api_key, model_id, engine_host, engine_port });
}

export async function get_agent({ api_key, model_id, engine_host, engine_port, run })
{
  const key = agent_key(api_key, model_id, engine_host, engine_port);
  if (cached_agent && cached_agent_key === key)
  {
    return cached_agent;
  }

  await dispose_cached_agent();
  run.event("stage_note", { text: "starting cursor agent" });
  cached_agent = await Agent.create({
    apiKey: api_key,
    model: { id: model_id },
    mode: "agent",
    local: {
      cwd: project_selected ? get_project_root() : engine_root_directory,
      settingSources: [],
      customTools: { spartan_engine_command: spartan_engine_command_tool },
    },
  });
  cached_agent_key = key;
  return cached_agent;
}
