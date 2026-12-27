#!/usr/bin/env node
/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the entry point. tools live in tools/, one file per domain, and the plumbing they share lives in core/

import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { ensure_advice } from "./advice_to_maintainers.mjs";
import { close_all_clients, set_target_preparation } from "./core/engine_session.mjs";
import { start_http_server, stop_http_server } from "./core/http_transport.mjs";
import { engine_host, engine_port, http_enabled, requested_transport, stdio_enabled } from "./core/options.mjs";
import { server } from "./core/registry.mjs";
import { append_debug_log } from "./debug_log.mjs";
import { ensure_headless_adopted } from "./tools/headless.mjs";
import "./tools/index.mjs";
import "./resources.mjs";

let shutting_down = false;

function shutdown(reason, exit_code = 0)
{
  if (shutting_down)
  {
    return;
  }
  shutting_down = true;
  try
  {
    stop_http_server();
  }
  catch
  {
  }
  close_all_clients();
  void append_debug_log({
    type: "server_stopping",
    source: "server",
    reason,
    exit_code,
    pid: process.pid,
  }).finally(() =>
  {
    if (reason !== "beforeExit")
    {
      process.exit(exit_code);
    }
  });
}

// stdout carries the protocol, so problems go to stderr and the debug log
function report_error(type, label, error, details = {})
{
  const message = error?.stack ?? error?.message ?? String(error);
  console.error(`spartan MCP ${label}: ${message}`);
  void append_debug_log({ type, source: "server", pid: process.pid, ...details, error: message });
}

function watch_process()
{
  process.on("uncaughtException", (error) =>
  {
    report_error("server_uncaught_exception", "uncaught exception", error, { code: error?.code ?? null });
    if (error?.code === "EPIPE")
    {
      shutdown("stdout_epipe", 0);
    }
  });
  process.on("unhandledRejection", (reason) => report_error("server_unhandled_rejection", "unhandled rejection", reason));
  process.stdout.on("error", (error) =>
  {
    if (error?.code === "EPIPE")
    {
      shutdown("stdout_epipe", 0);
      return;
    }
    console.error(`spartan MCP stdout error: ${error?.message ?? String(error)}`);
  });
  process.on("SIGINT", () => shutdown("SIGINT", 0));
  process.on("SIGTERM", () => shutdown("SIGTERM", 0));
  process.on("beforeExit", () => shutdown("beforeExit", 0));
}

async function start_stdio_server()
{
  const transport = new StdioServerTransport();
  transport.onerror = (error) => report_error("server_transport_error", "stdio transport error", error);
  await server.connect(transport);
  process.stdin.once("end", () => shutdown("stdin_end", 0));
  process.stdin.once("close", () => shutdown("stdin_close", 0));
}

void append_debug_log({
  type: "server_started",
  source: "server",
  engine_host,
  engine_port,
  transport: requested_transport,
  http_enabled,
  stdio_enabled,
  client_features: {
    idle_socket_reuse: true,
    idle_close_ms: 250,
    command_timeout_names: true,
    bridge_request_ids: true,
    async_task_reporting: true,
  },
});

watch_process();
set_target_preparation(ensure_headless_adopted);
server.server.onerror = (error) => report_error("server_protocol_error", "protocol error", error);

if (stdio_enabled)
{
  await start_stdio_server();
}
if (http_enabled)
{
  start_http_server();
}

void ensure_advice().catch((error) => console.error(`spartan MCP ensure_advice failed: ${error?.message ?? String(error)}`));
void ensure_headless_adopted();
