/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { advice_note_max_chars, advice_path, append_advice, read_advice, resolve_advice } from "../advice_to_maintainers.mjs";
import { current_engine, send_engine_command } from "../core/engine_session.mjs";
import { engine_host, engine_port, http_enabled, http_port, read_only_mode, stdio_enabled } from "../core/options.mjs";
import { edit_tool, read_only, register_local_tool, resource_registry, tool_registry, tool_result } from "../core/registry.mjs";
import { debug_log_path, read_debug_log } from "../debug_log.mjs";
import { search_capability_catalog } from "../knowledge.mjs";
import { engine_root, project_root, start_world } from "../project_paths.mjs";
import { json_schema_from_raw_shape, output_schemas, structured_error } from "../schemas.mjs";
import { get_shared_codebase } from "../shared_codebase.mjs";
import { async_tasks } from "./async_tasks.mjs";
import { headless_summary } from "./headless.mjs";

const codebase = get_shared_codebase();

register_local_tool("spartan_status", {
  title: "Spartan Status",
  description: "Return Spartan MCP bridge, engine, and codebase-index status.",
  inputSchema: {},
  outputSchema: output_schemas.spartan_status,
  annotations: read_only,
}, async () =>
{
  const engine_status = await send_engine_command("engine_status");
  const transport =
    stdio_enabled && http_enabled ? "stdio+http" :
    http_enabled ? "http" :
    "stdio";
  return tool_result({
    ok: engine_status.code !== "project_mismatch",
    server: "spartan-engine",
    transport,
    http_endpoint: http_enabled ? `http://127.0.0.1:${http_port}/mcp` : null,
    engine_root,
    project_root,
    start_world,
    engine_host,
    engine_port: current_engine().port,
    default_engine_port: engine_port,
    headless: headless_summary(),
    read_only_mode,
    engine: engine_status,
    codebase: codebase.status(),
    features: {
      bridge_request_ids: true,
      async_task_reporting: true,
    },
    async_tasks: {
      total: async_tasks.size,
      active: [...async_tasks.values()].filter((task) => task.status === "queued" || task.status === "running").length,
    },
  });
});

register_local_tool("search_codebase", {
  title: "Search Codebase",
  description: "Search Spartan source code using a local keyword index. Use this for source questions instead of filesystem tools.",
  inputSchema: {
    query: z.string(),
    top_k: z.number().int().min(1).max(25).optional(),
  },
  outputSchema: output_schemas.search_codebase,
  annotations: read_only,
}, async ({ query, top_k }) =>
{
  if (!query?.trim())
  {
    return tool_result(structured_error("query is required", { code: "invalid_arguments" }));
  }

  const results = await codebase.search(query, top_k ?? 8);
  return tool_result({
    ok: true,
    ready: codebase.status().ready,
    query,
    results,
  });
});

register_local_tool("read_source_file", {
  title: "Read Source File",
  description: "Read a validated Spartan source file by project-relative path and optional line range.",
  inputSchema: {
    path: z.string(),
    start_line: z.number().int().min(1).optional(),
    line_count: z.number().int().min(1).max(400).optional(),
  },
  outputSchema: output_schemas.read_source_file,
  annotations: read_only,
}, async ({ path, start_line, line_count }) =>
{
  try
  {
    const file = await codebase.read_file(path, {
      start_line: start_line ?? 1,
      line_count: line_count ?? 160,
    });
    return tool_result({
      ok: true,
      ...file,
    });
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, {
      code: "source_read_failed",
      suggested_action: "use search_codebase first and pass a returned project-relative path",
    }));
  }
});

register_local_tool("search_capabilities", {
  title: "Search Capabilities",
  description: "Search Spartan MCP tools and resources by natural language. Use this before guessing tool names.",
  inputSchema: {
    query: z.string().optional(),
    limit: z.number().int().min(1).max(25).optional(),
  },
  outputSchema: output_schemas.search_capabilities,
  annotations: read_only,
}, async ({ query, limit }) =>
{
  return tool_result({
    ok: true,
    query: query ?? "",
    matches: search_capability_catalog(tool_registry, resource_registry, query ?? "", limit ?? 8),
  });
});

register_local_tool("get_capability_details", {
  title: "Get Capability Details",
  description: "Return full schema and metadata for one Spartan MCP tool or resource.",
  inputSchema: {
    name: z.string(),
  },
  outputSchema: output_schemas.get_capability_details,
  annotations: read_only,
}, async ({ name }) =>
{
  const tool = tool_registry.get(name);
  if (tool)
  {
    return tool_result({
      ok: true,
      name,
      kind: "tool",
      tool: {
        name: tool.name,
        title: tool.title,
        description: tool.description,
        inputSchema: json_schema_from_raw_shape(tool.inputSchema),
        outputSchema: json_schema_from_raw_shape(tool.outputSchema),
        annotations: tool.annotations,
      },
    });
  }

  const resource = resource_registry.get(name) ?? [...resource_registry.values()].find((entry) => entry.uri === name);
  if (resource)
  {
    return tool_result({
      ok: true,
      name: resource.name,
      kind: "resource",
      resource,
    });
  }

  return tool_result(structured_error(`unknown capability: ${name}`, {
    code: "unknown_capability",
    suggested_action: "call search_capabilities with a natural language query",
  }));
});

register_local_tool("advice_to_maintainers_read", {
  title: "Advice To Maintainers Read",
  description: "Read advice_to_maintainers.md, the list of engine and MCP bugs and UX improvements that agents have asked the maintainers to fix. Read it before reporting so the same item is not added twice. It is not agent memory and holds no how-tos.",
  inputSchema: {},
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: read_only,
}, async () =>
{
  return tool_result({
    ok: true,
    path: advice_path,
    advice: await read_advice(),
  });
});

register_local_tool("advice_to_maintainers_append", {
  title: "Advice To Maintainers Append",
  description: `Report one thing you want the maintainers to fix. kind 'bug' is something that behaves wrong (a crash, a wrong result, a misleading receipt, a rendering defect); kind 'ux' is something that made the work harder than it should be (a missing tool or argument, a slow or noisy response, a workflow that needs a workaround). Write one item under ${advice_note_max_chars} chars: where it happens, what goes wrong or is missing, and what would fix it. Today's date is added. Not for lessons, how-tos or session notes. Returns a receipt, not the whole file.`,
  inputSchema: {
    kind: z.enum(["bug", "ux"]),
    note: z.string(),
  },
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: edit_tool,
}, async ({ kind, note }) =>
{
  try
  {
    return tool_result({
      ok: true,
      path: advice_path,
      ...(await append_advice(kind, note)),
    });
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, {
      code: "advice_to_maintainers_update_failed",
      suggested_action: "pass kind 'bug' or 'ux' and one short note, then retry",
    }));
  }
});

register_local_tool("advice_to_maintainers_resolve", {
  title: "Advice To Maintainers Resolve",
  description: "Remove one item from advice_to_maintainers.md once it is fixed and you have verified the fix. match is text that appears in exactly one item.",
  inputSchema: {
    match: z.string(),
  },
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: edit_tool,
}, async ({ match }) =>
{
  try
  {
    return tool_result({
      ok: true,
      path: advice_path,
      ...(await resolve_advice(match)),
    });
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, {
      code: "advice_to_maintainers_update_failed",
      suggested_action: "call advice_to_maintainers_read and pass text that appears in exactly one item",
    }));
  }
});

register_local_tool("engine_command", {
  title: "Engine Command",
  description: "Send any native engine bridge command by name with an args object. Use it for commands added to the engine after this MCP server started (they have no dedicated tool until Cursor respawns the server), or when a dedicated tool is missing an argument. Prefer the dedicated tool when one exists.",
  inputSchema: {
    command: z.string().min(1),
    args: z.record(z.string(), z.any()).optional(),
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
  traceLocal: false,
}, async ({ command, args }) =>
{
  return tool_result(await send_engine_command(command, args ?? {}));
});

register_local_tool("debug_log_read", {
  title: "Debug Log Read",
  description: "Read recent Spartan MCP debug trace entries, including assistant prompts and engine command results.",
  inputSchema: {
    limit: z.number().int().min(1).max(500).optional(),
  },
  outputSchema: output_schemas.debug_log,
  annotations: read_only,
}, async ({ limit }) =>
{
  return tool_result({
    ok: true,
    path: debug_log_path,
    log: await read_debug_log(limit ?? 80),
  });
});
