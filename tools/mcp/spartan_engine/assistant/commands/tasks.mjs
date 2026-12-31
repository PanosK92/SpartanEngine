/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// commands that run in the background and are polled for

import { engine_tool_names, scene_mutating_tool_names } from "../tool_names.mjs";
import { dispatch_assistant_command } from "./dispatch.mjs";

const assistant_async_tasks = new Map();

const maximum_assistant_async_tasks = 100;

let next_assistant_async_task_id = 1;

function assistant_async_task_receipt(task)
{
  return {
    id: task.id,
    tool: task.tool,
    status: task.status,
    started_at: task.started_at,
    completed_at: task.completed_at,
    duration_ms: task.completed_at_ms ? task.completed_at_ms - task.started_at_ms : Date.now() - task.started_at_ms,
    is_error: task.status === "failed",
    result: task.result,
    error: task.error,
  };
}

function prune_assistant_async_tasks(required_slots = 0)
{
  const target_size = maximum_assistant_async_tasks - required_slots;
  for (const [id, task] of assistant_async_tasks)
  {
    if (assistant_async_tasks.size <= target_size)
    {
      break;
    }
    if (task.status === "completed" || task.status === "failed")
    {
      assistant_async_tasks.delete(id);
    }
  }
}

async function run_assistant_async_task(task, context, command, args)
{
  task.status = "running";
  try
  {
    const result = await dispatch_assistant_command(context, command, args);
    task.result = result;
    task.error = result?.ok === false ? result.error ?? "command failed" : null;
    task.status = result?.ok === false ? "failed" : "completed";
  }
  catch (error)
  {
    task.result = null;
    task.error = error.message;
    task.status = "failed";
  }
  finally
  {
    task.completed_at_ms = Date.now();
    task.completed_at = new Date(task.completed_at_ms).toISOString();
    prune_assistant_async_tasks();
  }
}

// an answer ends the command, undefined hands it on to the engine as it is
export const task_commands = {
  async async_task_start({ context, args })
  {
    const target = String(args.tool ?? "").trim();
    if (!target)
    {
      return { ok: false, error: "async_task_start requires tool and optional args", code: "invalid_arguments" };
    }
    if (["async_task_start", "async_task_get", "async_task_list"].includes(target))
    {
      return { ok: false, error: "async task commands cannot start async task commands", code: "invalid_arguments" };
    }
    if (!engine_tool_names.has(target))
    {
      return { ok: false, error: `unknown async task tool ${target}`, code: "target_resolution_failed" };
    }
    const target_args = args.args ?? {};
    if (!target_args || typeof target_args !== "object" || Array.isArray(target_args))
    {
      return { ok: false, error: "async_task_start args must be an object", code: "invalid_arguments" };
    }
    prune_assistant_async_tasks(1);
    if (assistant_async_tasks.size >= maximum_assistant_async_tasks)
    {
      return {
        ok: false,
        error: "async task registry is full, wait for a running task to finish",
        code: "async_task_capacity_reached",
      };
    }
    const started_at_ms = Date.now();
    const task = {
      id: `cursor_task_${started_at_ms}_${next_assistant_async_task_id++}`,
      tool: target,
      status: "queued",
      started_at_ms,
      started_at: new Date(started_at_ms).toISOString(),
      completed_at_ms: null,
      completed_at: null,
      result: null,
      error: null,
    };
    assistant_async_tasks.set(task.id, task);
    if (scene_mutating_tool_names.has(target))
    {
      context.mark_scene_mutation?.();
    }
    const task_promise = run_assistant_async_task(task, context, target, target_args);
    context.assistant_async_task_promises ??= new Set();
    context.assistant_async_task_promises.add(task_promise);
    void task_promise.finally(() =>
    {
      context.assistant_async_task_promises?.delete(task_promise);
    });
    return { ok: true, task: assistant_async_task_receipt(task) };
  },

  async async_task_get({ args })
  {
    const id = String(args.id ?? "").trim();
    const task = assistant_async_tasks.get(id);
    if (!task)
    {
      return { ok: false, error: "async task not found", code: "target_resolution_failed" };
    }
    return { ok: true, task: assistant_async_task_receipt(task) };
  },

  async async_task_list()
  {
    return { ok: true, tasks: [...assistant_async_tasks.values()].map(assistant_async_task_receipt) };
  },
};
