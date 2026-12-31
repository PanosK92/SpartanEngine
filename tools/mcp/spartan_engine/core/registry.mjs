/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the one place tools and resources are registered, every transport serves what is listed here

import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { z } from "zod";
import { append_debug_log } from "../debug_log.mjs";
import { is_zod_schema, normalize_result, output_schemas, parse_raw_shape, structured_error } from "../schemas.mjs";
import { run_on_target, send_engine_command } from "./engine_session.mjs";
import { read_only_mode } from "./options.mjs";

export const server = new McpServer({
  name: "spartan-engine",
  version: "0.1.0",
});

export const read_only = {
  readOnlyHint: true,
  destructiveHint: false,
  idempotentHint: true,
  openWorldHint: false,
};

export const edit_tool = {
  readOnlyHint: false,
  destructiveHint: false,
  idempotentHint: false,
  openWorldHint: true,
};

export const destructive_tool = {
  readOnlyHint: false,
  destructiveHint: true,
  idempotentHint: false,
  openWorldHint: true,
};

export function tool_result(result)
{
  const normalized = normalize_result(result);
  return {
    structuredContent: normalized,
    content: [{ type: "text", text: JSON.stringify(normalized) }],
    isError: !normalized.ok,
  };
}

export const tool_registry = new Map();
export const resource_registry = new Map();
const resource_readers = new Map();
const target_port_schema = z.number().int().min(1024).max(65535).optional().describe("send this call to the engine on this port (e.g. a headless_start port) instead of the server's current target");

export function register_local_tool(name, config, handler)
{
  if (read_only_mode && config.annotations && !config.annotations.readOnlyHint)
  {
    return;
  }

  // loose so args added to the engine after this server started still reach it instead of being stripped
  const input_schema = is_zod_schema(config.inputSchema)
    ? config.inputSchema
    : z.looseObject({
      ...(config.inputSchema ?? {}),
      target_port: target_port_schema,
    });
  const validated_handler = async (args) =>
  {
    const started_at = Date.now();
    let result;
    try
    {
      const { target_port, ...tool_args } = args ?? {};
      const parsed = parse_raw_shape(input_schema, tool_args);
      if (!parsed.ok)
      {
        result = tool_result(parsed.error);
      }
      else if (target_port !== undefined && !(Number.isInteger(target_port) && target_port >= 1024 && target_port <= 65535))
      {
        result = tool_result(structured_error("target_port must be an integer port between 1024 and 65535", { code: "invalid_arguments" }));
      }
      else
      {
        result = await run_on_target(target_port, () => handler(parsed.value));
        const output_schema = config.outputSchema;
        if (output_schema?.safeParse && result?.structuredContent)
        {
          const output = output_schema.safeParse(result.structuredContent);
          if (!output.success)
          {
            result = tool_result(structured_error("tool output failed its declared schema", { code: "invalid_tool_output", retryable: false }));
          }
        }
      }
      if (config.traceLocal !== false && name !== "debug_log_read")
      {
        await append_debug_log({
          type: "local_tool",
          source: "server",
          tool: name,
          args,
          duration_ms: Date.now() - started_at,
          ok: !result?.isError,
          result: result?.structuredContent,
        });
      }
      return result;
    }
    catch (error)
    {
      if (config.traceLocal !== false)
      {
        await append_debug_log({
          type: "local_tool",
          source: "server",
          tool: name,
          args,
          duration_ms: Date.now() - started_at,
          ok: false,
          error: error.message,
        });
      }
      throw error;
    }
  };
  const tool = {
    name,
    title: config.title ?? name.replaceAll("_", " "),
    description: config.description ?? "",
    inputSchema: input_schema,
    outputSchema: config.outputSchema,
    annotations: config.annotations,
    handler: validated_handler,
  };

  tool_registry.set(name, tool);
  server.registerTool(name, {
    title: tool.title,
    description: tool.description,
    inputSchema: input_schema,
    outputSchema: tool.outputSchema,
    annotations: tool.annotations,
  }, validated_handler);
}

// a tool that maps straight onto one engine command
export function register_tool(name, description, schema, command, options = {})
{
  register_local_tool(name, {
    title: options.title ?? name.replaceAll("_", " "),
    description,
    inputSchema: schema,
    outputSchema: options.outputSchema ?? output_schemas.generic,
    annotations: options.annotations,
    traceLocal: false,
  }, async (args) =>
  {
    let mapped_args = args;
    try
    {
      const map_args = options.map_args ?? ((value) => value);
      mapped_args = map_args(args);
    }
    catch (error)
    {
      return tool_result(structured_error(error.message, { code: "invalid_arguments" }));
    }

    const result = await send_engine_command(command, mapped_args);
    return tool_result(result);
  });
}

export function register_text_resource(name, uri, title, description, read_text, mime_type = "text/markdown")
{
  const resource = {
    name,
    uri,
    title,
    description,
    mimeType: mime_type,
  };
  resource_registry.set(name, resource);
  resource_readers.set(uri, read_text);

  if (typeof server.registerResource === "function")
  {
    server.registerResource(name, uri, {
      title,
      description,
      mimeType: mime_type,
    }, async (resource_uri) =>
    {
      const text = await read_text();
      return {
        contents: [{ uri: resource_uri.href ?? uri, mimeType: mime_type, text }],
      };
    });
  }
}

// null when no resource has this uri
export async function read_resource(uri)
{
  const read_text = resource_readers.get(uri);
  return read_text ? await read_text() : null;
}
