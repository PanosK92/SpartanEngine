/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { read_only, register_local_tool, tool_registry, tool_result } from "../core/registry.mjs";
import { normalize_result, output_schemas, parse_raw_shape, structured_error } from "../schemas.mjs";

export const async_tasks = new Map();
let next_async_task_id = 1;

function async_task_receipt(task)
{
  return {
    id: task.id,
    tool: task.tool,
    status: task.status,
    started_at: task.started_at,
    completed_at: task.completed_at,
    duration_ms: task.completed_at ? task.completed_at_ms - task.started_at_ms : Date.now() - task.started_at_ms,
    is_mutating: task.is_mutating,
    is_error: task.is_error,
    result: task.result,
  };
}

function prune_async_tasks()
{
  if (async_tasks.size <= 100)
  {
    return;
  }

  for (const [id, task] of async_tasks)
  {
    if (task.status === "completed" || task.status === "failed")
    {
      async_tasks.delete(id);
      if (async_tasks.size <= 100)
      {
        return;
      }
    }
  }
}

async function run_async_task(task, tool, args)
{
  task.status = "running";
  try
  {
    const result = await tool.handler(args);
    task.result = normalize_result(
      result?.structuredContent ??
      {
        ok: false,
        error: "tool returned no structured result",
      },
    );
    task.is_error = Boolean(result?.isError) || task.result.ok === false;
    task.status = task.is_error ? "failed" : "completed";
  }
  catch (error)
  {
    task.result = structured_error(error.message, { code: "async_task_failed" });
    task.is_error = true;
    task.status = "failed";
  }
  finally
  {
    task.completed_at_ms = Date.now();
    task.completed_at = new Date(task.completed_at_ms).toISOString();
    prune_async_tasks();
  }
}

register_local_tool("async_task_start", {
  title: "async task start",
  description: "Start a registered Spartan MCP tool in the background and return a task id for polling.",
  inputSchema: {
    tool: z.string(),
    args: z.record(z.string(), z.any()).optional(),
    arguments: z.record(z.string(), z.any()).optional().describe("alias of args"),
  },
  outputSchema: output_schemas.async_task,
}, async ({ tool: requested_tool, args: direct_args, arguments: alias_args }) =>
{
  if (direct_args && alias_args)
  {
    return tool_result(structured_error("pass the tool arguments as args or arguments, not both", { code: "invalid_arguments" }));
  }
  const args = direct_args ?? alias_args ?? {};
  const tool = requested_tool.trim();
  if (!tool)
  {
    return tool_result(structured_error("async task tool is required", { code: "invalid_arguments" }));
  }
  if (["async_task_start", "async_task_get", "async_task_list"].includes(tool))
  {
    return tool_result(structured_error("async task tools cannot start themselves", { code: "invalid_arguments" }));
  }

  const target = tool_registry.get(tool);
  if (!target)
  {
    return tool_result(structured_error(`unknown async task tool ${tool}`, { code: "target_resolution_failed" }));
  }

  const parsed = parse_raw_shape(target.inputSchema, args);
  if (!parsed.ok)
  {
    return tool_result(parsed.error);
  }

  const started_at_ms = Date.now();
  const task = {
    id: `task_${next_async_task_id++}`,
    tool,
    status: "queued",
    started_at_ms,
    started_at: new Date(started_at_ms).toISOString(),
    completed_at_ms: null,
    completed_at: null,
    is_mutating:
      target.annotations?.readOnlyHint !== true,
    is_error: false,
    result: null,
  };
  async_tasks.set(task.id, task);
  void run_async_task(task, target, parsed.value);

  return tool_result({
    ok: true,
    task: async_task_receipt(task),
  });
});

register_local_tool("async_task_get", {
  title: "async task get",
  description: "Read the current status and result of an async Spartan MCP task.",
  inputSchema: {
    id: z.string(),
  },
  outputSchema: output_schemas.async_task,
  annotations: read_only,
}, async ({ id }) =>
{
  const task = async_tasks.get(id);
  if (!task)
  {
    return tool_result(structured_error("async task not found", { code: "target_resolution_failed" }));
  }

  return tool_result({
    ok: true,
    task: async_task_receipt(task),
  });
});

register_local_tool("async_task_list", {
  title: "async task list",
  description: "List recent async Spartan MCP tasks.",
  inputSchema: {},
  outputSchema: output_schemas.async_task_list,
  annotations: read_only,
}, async () =>
{
  return tool_result({
    ok: true,
    tasks: [...async_tasks.values()].map((task) => async_task_receipt(task)),
  });
});
