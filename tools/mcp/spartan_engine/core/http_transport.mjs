/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// a small json-rpc shim for clients that cannot launch a stdio server

import http from "node:http";
import { append_debug_log } from "../debug_log.mjs";
import { project_root } from "../project_paths.mjs";
import { json_schema_from_raw_shape, parse_raw_shape, structured_error } from "../schemas.mjs";
import { get_shared_codebase } from "../shared_codebase.mjs";
import { engine } from "./engine_session.mjs";
import { engine_host, engine_port, http_port, stdio_enabled } from "./options.mjs";
import { read_resource, resource_registry, tool_registry, tool_result } from "./registry.mjs";

function http_tool_list()
{
  return [...tool_registry.values()].map((tool) =>
  {
    const entry = {
      name: tool.name,
      title: tool.title,
      description: tool.description,
      inputSchema: json_schema_from_raw_shape(tool.inputSchema),
    };
    if (tool.outputSchema)
    {
      entry.outputSchema = json_schema_from_raw_shape(tool.outputSchema);
    }
    if (tool.annotations)
    {
      entry.annotations = tool.annotations;
    }
    return entry;
  });
}

function http_resource_list()
{
  return [...resource_registry.values()].map((resource) => ({
    uri: resource.uri,
    name: resource.name,
    title: resource.title,
    description: resource.description,
    mimeType: resource.mimeType,
  }));
}

function http_resource_templates()
{
  return [
    {
      uriTemplate: "spartan://source/{path}",
      name: "source_file",
      title: "Spartan Source File",
      description: "Read source files through the read_source_file tool using project-relative paths.",
      mimeType: "text/plain",
    },
  ];
}

function json_rpc_result(id, result)
{
  return {
    jsonrpc: "2.0",
    id,
    result,
  };
}

function json_rpc_error(id, code, message)
{
  return {
    jsonrpc: "2.0",
    id: id ?? null,
    error: {
      code,
      message,
    },
  };
}

async function handle_http_rpc(message)
{
  if (!message || typeof message !== "object" || message.jsonrpc !== "2.0")
  {
    return json_rpc_error(null, -32600, "invalid json-rpc request");
  }

  const has_id = Object.prototype.hasOwnProperty.call(message, "id");
  const id = message.id;
  const method = message.method;
  if (!has_id && method?.startsWith("notifications/"))
  {
    return null;
  }

  if (method === "initialize")
  {
    return json_rpc_result(id, {
      protocolVersion: typeof message.params?.protocolVersion === "string" ? message.params.protocolVersion : "2025-06-18",
      capabilities: {
        tools: {
          listChanged: false,
        },
        resources: {},
        logging: {},
      },
      serverInfo: {
        name: "spartan-engine",
        title: "Spartan Engine MCP",
        version: "0.1.0",
      },
      instructions: "Use spartan_status first, search_codebase for source questions, and engine tools for live scene control.",
    });
  }

  if (method === "ping")
  {
    return json_rpc_result(id, {});
  }

  if (method === "tools/list")
  {
    return json_rpc_result(id, {
      tools: http_tool_list(),
    });
  }

  if (method === "resources/list")
  {
    return json_rpc_result(id, {
      resultType: "complete",
      resources: http_resource_list(),
    });
  }

  if (method === "resources/templates/list")
  {
    return json_rpc_result(id, {
      resultType: "complete",
      resourceTemplates: http_resource_templates(),
    });
  }

  if (method === "resources/read")
  {
    const uri = message.params?.uri;
    const resource = [...resource_registry.values()].find((entry) => entry.uri === uri);
    const text = await read_resource(uri);
    if (!resource || text === null)
    {
      return json_rpc_error(id, -32602, `resource not found: ${uri}`);
    }

    return json_rpc_result(id, {
      resultType: "complete",
      contents: [{ uri, mimeType: resource.mimeType, text }],
    });
  }

  if (method === "tools/call")
  {
    const name = message.params?.name;
    const args = message.params?.arguments ?? {};
    const tool = tool_registry.get(name);
    if (!tool)
    {
      return json_rpc_error(id, -32602, `unknown tool: ${name}`);
    }

    try
    {
      const parsed = parse_raw_shape(tool.inputSchema, args);
      if (!parsed.ok)
      {
        return json_rpc_result(id, tool_result(parsed.error));
      }

      const result = await tool.handler(parsed.value);
      return json_rpc_result(id, result);
    }
    catch (error)
    {
      return json_rpc_result(id, tool_result(structured_error(error.message)));
    }
  }

  return json_rpc_error(id, -32601, `method not found: ${method}`);
}

function send_http_json(response, status_code, payload)
{
  const text = JSON.stringify(payload);
  response.writeHead(status_code, {
    "content-type": "application/json",
    "content-length": Buffer.byteLength(text),
    "access-control-allow-origin": "*",
  });
  response.end(text);
}

let active_http_server = null;

export function start_http_server()
{
  const http_server = http.createServer((request, response) =>
  {
    const pathname = (request.url ?? "/").split("?")[0];

    if (request.method === "OPTIONS")
    {
      response.writeHead(204, {
        "access-control-allow-origin": "*",
        "access-control-allow-methods": "GET,POST,DELETE,OPTIONS",
        "access-control-allow-headers": "content-type,authorization,mcp-session-id,mcp-protocol-version",
        "access-control-expose-headers": "mcp-session-id",
      });
      response.end();
      return;
    }

    if (request.method === "GET" && pathname === "/health")
    {
      send_http_json(response, 200, {
        ok: true,
        server: "spartan-engine",
        endpoint: `http://127.0.0.1:${http_port}/mcp`,
        project_root,
        engine_host,
        engine_port: engine.port,
        default_engine_port: engine_port,
        codebase: get_shared_codebase().status(),
      });
      return;
    }

    if (pathname === "/mcp" && request.method === "GET")
    {
      response.writeHead(405, {
        "allow": "POST, DELETE, OPTIONS",
        "access-control-allow-origin": "*",
      });
      response.end();
      return;
    }

    if (pathname === "/mcp" && request.method === "DELETE")
    {
      response.writeHead(204, {
        "access-control-allow-origin": "*",
      });
      response.end();
      return;
    }

    if (request.method !== "POST" || pathname !== "/mcp")
    {
      send_http_json(response, 404, {
        ok: false,
        error: "not found",
      });
      return;
    }

    let body = "";
    request.on("data", (chunk) =>
    {
      body += chunk.toString("utf8");
      if (body.length > 8 * 1024 * 1024)
      {
        request.destroy();
      }
    });

    request.on("end", async () =>
    {
      let message;
      try
      {
        message = JSON.parse(body);
      }
      catch
      {
        send_http_json(response, 400, json_rpc_error(null, -32700, "parse error"));
        return;
      }

      const messages = Array.isArray(message) ? message : [message];
      const results = [];
      for (const entry of messages)
      {
        const result = await handle_http_rpc(entry);
        if (result)
        {
          results.push(result);
        }
      }

      if (results.length === 0)
      {
        response.writeHead(202);
        response.end();
      }
      else
      {
        send_http_json(response, 200, Array.isArray(message) ? results : results[0]);
      }
    });
  });

  http_server.on("error", (error) =>
  {
    const message = error?.message ?? String(error);
    console.error(`spartan MCP HTTP server error on 127.0.0.1:${http_port}: ${message}`);
    void append_debug_log({
      type: "http_server_error",
      source: "server",
      http_port,
      code: error?.code ?? null,
      error: message,
    });
    if (active_http_server === http_server)
    {
      active_http_server = null;
    }
    if (!stdio_enabled)
    {
      process.exitCode = 1;
    }
  });

  http_server.listen(http_port, "127.0.0.1", () =>
  {
    console.error(`spartan MCP HTTP listening on http://127.0.0.1:${http_port}/mcp`);
  });
  active_http_server = http_server;
}

export function stop_http_server()
{
  active_http_server?.close();
  active_http_server = null;
}
