/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// command line and environment options, validated once at startup

import { project_root } from "../project_paths.mjs";

// The client may start us in a different checkout. Relative captures and world
// summaries use the same working directory as the selected editor.
process.chdir(project_root);

const defaults = {
  host: process.env.SPARTAN_ENGINE_HOST ?? "127.0.0.1",
  port: Number.parseInt(process.env.SPARTAN_ENGINE_PORT ?? "47777", 10),
  timeout_ms: Number.parseInt(process.env.SPARTAN_ENGINE_TOOL_TIMEOUT_MS ?? "30000", 10),
};

function read_arg(name, fallback)
{
  const prefix = `--${name}=`;
  const match = process.argv.find((arg) => arg.startsWith(prefix));
  if (!match)
  {
    return fallback;
  }

  return match.slice(prefix.length);
}

export const engine_host = read_arg("host", defaults.host);
export const engine_port = Number.parseInt(read_arg("port", String(defaults.port)), 10);
export const engine_timeout_ms = Number.parseInt(read_arg("timeout-ms", String(defaults.timeout_ms)), 10);
export const requested_transport = read_arg("transport", "stdio");
export const http_enabled = requested_transport === "http" || process.argv.includes("--http") || process.argv.some((arg) => arg.startsWith("--http-port="));
export const stdio_enabled = !process.argv.includes("--no-stdio") && requested_transport !== "http";
export const http_port = Number.parseInt(read_arg("http-port", process.env.SPARTAN_MCP_HTTP_PORT ?? "8765"), 10);
export const read_only_mode = process.argv.includes("--read-only") || ["1", "true", "yes", "on"].includes(String(process.env.SPARTAN_MCP_READ_ONLY ?? "").toLowerCase());

if (!Number.isInteger(engine_port) || engine_port <= 0 || engine_port > 65535)
{
  console.error("invalid spartan engine port");
  process.exit(1);
}

if (!Number.isInteger(engine_timeout_ms) || engine_timeout_ms <= 0)
{
  console.error("invalid spartan engine timeout");
  process.exit(1);
}

if (http_enabled && (!Number.isInteger(http_port) || http_port <= 0 || http_port > 65535))
{
  console.error("invalid spartan MCP HTTP port");
  process.exit(1);
}
