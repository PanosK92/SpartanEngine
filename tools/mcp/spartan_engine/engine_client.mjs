/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import net from "node:net";
import path from "node:path";
import { checked_world, project_root, project_selected } from "./project_paths.mjs";
import { append_debug_log } from "./debug_log.mjs";

function protocol_value(value) {
  if (Array.isArray(value))
  {
    // scalar arrays stay comma separated, structured ones travel as json
    const structured = value.some(
      (entry) => entry !== null && typeof entry === "object",
    );
    return structured
      ? JSON.stringify(value)
      : value.join(",");
  }

  if (value !== null && typeof value === "object")
  {
    return JSON.stringify(value);
  }

  if (typeof value === "boolean")
  {
    return value ? "true" : "false";
  }

  return String(value);
}

function command_line(command, args = {}) {
  const parts = [command];
  for (const [key, value] of Object.entries(args))
  {
    if (value === undefined || value === null)
    {
      continue;
    }

    parts.push(`${key}=${encodeURIComponent(protocol_value(value))}`);
  }

  return `${parts.join(" ")}\n`;
}

export class EngineClient {
  constructor({
    host,
    port,
    timeout_ms,
    connect_timeout_ms = 5000,
    source = "engine_client",
    idle_close_ms = 250,
  }) {
    this.host = host;
    this.port = port;
    this.timeout_ms = timeout_ms;
    this.connect_timeout_ms = connect_timeout_ms;
    this.source = source;
    this.socket = null;
    this.verified_socket = null;
    this.buffer = "";
    this.pending = [];
    this.pending_by_request_id = new Map();
    this.next_request_id = 1;
    this.connecting = null;
    this.idle_close_timer = null;
    this.idle_close_ms = idle_close_ms;
  }

  async command(command, args = {}, timeout_ms = this.timeout_ms) {
    this.cancel_idle_close();
    const started_at = Date.now();
    const request_id = `${this.source}-${Date.now().toString(36)}-${this.next_request_id++}`;
    let socket;
    const finish = (result, phase = "response") => {
      if (project_selected && command === "engine_status" && result?.ok)
      {
        const matches = value => typeof value === "string" && path.isAbsolute(value) && path.relative(project_root, value) === "";
        if (!matches(result.project_root) || !matches(result.working_directory))
        {
          this.verified_socket = null;
          result = {
            ...result, ok: false, code: "project_mismatch", retryable: false,
            error: 'expected project and working directory ' + project_root + ', bridge reported ' +
              (result.project_root || 'no project root') + ' and ' + (result.working_directory || 'no working directory'),
            suggested_action: "use a matching editor with --project-root on the selected port",
          };
        }
        else
        {
          this.verified_socket = socket;
        }
      }
      void append_debug_log({
        type: "engine_command",
        source: this.source,
        request_id,
        host: this.host,
        port: this.port,
        command,
        args,
        timeout_ms,
        duration_ms: Date.now() - started_at,
        phase,
        ok: Boolean(result?.ok),
        result,
      });
      return result;
    };

    const connected = await this.ensure_connected();
    if (!connected)
    {
      return finish({
        ok: false,
        error:
          `engine connection for ${command} timed out after ` +
          `${this.connect_timeout_ms}ms`,
        code: "engine_connect_timeout",
        retryable: true,
        suggested_action: "restart the engine MCP bridge or close the client currently holding the bridge connection",
      }, "connect");
    }
    if (!this.socket || this.socket.destroyed)
    {
      this.close();
      const reconnected = await this.ensure_connected();
      if (!reconnected || !this.socket || this.socket.destroyed)
      {
        return finish({ ok: false, error: "engine connection is not available" }, "connect");
      }
    }

    // A reused port may belong to a different editor. Verify each connection before using it.
    socket = this.socket;
    if (project_selected && command !== "engine_status")
    {
      if (command === "world_load" || command === "world_save")
      {
        try
        {
          if (args.path) args = { ...args, path: checked_world(args.path, command === "world_load") };
        }
        catch (error)
        {
          this.schedule_idle_close();
          return finish({ ok: false, code: "invalid_world_path", error: error.message });
        }
      }
      const saving_current = (command === "world_save" && !args.path) || command === "world_resources_clean";
      if (this.verified_socket !== socket || saving_current)
      {
        const status = await this.command("engine_status", {}, timeout_ms);
        if (!status.ok) return status;
        this.cancel_idle_close();
        if (socket !== this.socket || socket.destroyed || this.verified_socket !== socket)
        {
          return finish({ ok: false, code: "engine_unavailable", error: "connection changed during project verification" });
        }
        if (saving_current)
        {
          try
          {
            checked_world(status.world_path || "", false);
          }
          catch (error)
          {
            this.schedule_idle_close();
            return finish({ ok: false, code: "invalid_world_path", error: error.message });
          }
        }
      }
    }

    return new Promise((resolve) => {
      const request = {
        request_id,
        resolve,
        finish,
        completed: false,
        timer: setTimeout(() => {
          this.finish_request(request, request.finish({
            ok: false,
            error: `engine command ${command} timed out after ${timeout_ms}ms`,
            code: "engine_timeout",
            command,
            request_id,
            retryable: false,
            suggested_action: "reconnect and inspect state before retrying, never retry mutations automatically",
          }, "timeout"));
          this.fail_all(
            `engine connection closed after ${command} timed out`,
          );
          this.close();
        }, timeout_ms),
      };

      this.pending.push(request);
      this.pending_by_request_id.set(request_id, request);
      try
      {
        this.socket.write(command_line(command, { ...args, __request_id: request_id }));
      }
      catch (error)
      {
        this.finish_request(request, finish({ ok: false, error: `engine write failed, ${error.message}` }, "write"));
        this.close();
      }
    });
  }

  async ensure_connected(timeout_ms = this.connect_timeout_ms) {
    this.cancel_idle_close();
    if (this.socket && !this.socket.destroyed && !this.socket.writableEnded)
    {
      return true;
    }

    if (this.connecting)
    {
      return this.connecting;
    }

    this.connecting = new Promise((resolve) => {
      const socket = net.createConnection({ host: this.host, port: this.port });
      this.socket = socket;
      this.verified_socket = null;
      this.buffer = "";
      let settled = false;

      const finish = (ok) => {
        if (settled)
        {
          return;
        }

        settled = true;
        clearTimeout(connect_timer);
        this.connecting = null;
        resolve(ok);
      };

      const connect_timer = setTimeout(() => {
        socket.destroy();
        this.socket = null;
        finish(false);
      }, timeout_ms);
      connect_timer.unref?.();

      socket.on("connect", () => {
        finish(true);
      });

      socket.on("data", (chunk) => {
        this.handle_data(chunk.toString("utf8"));
      });

      socket.on("error", (error) => {
        this.fail_all(`engine connection failed, ${error.message}`);
        finish(false);
      });

      socket.on("close", () => {
        this.fail_all("engine connection closed");
        if (this.socket === socket)
        {
          this.socket = null;
        }
        finish(false);
      });
    });

    return this.connecting;
  }

  handle_data(text) {
    this.buffer += text;

    let newline = this.buffer.indexOf("\n");
    while (newline !== -1)
    {
      const line = this.buffer.slice(0, newline).trim();
      this.buffer = this.buffer.slice(newline + 1);
      let parsed = null;
      try
      {
        parsed = JSON.parse(line);
      }
      catch (error)
      {
        const request = this.pending.shift();
        if (request)
        {
          this.pending_by_request_id.delete(request.request_id);
          this.resolve_request(
            request,
            request.finish(
              {
                ok: false,
                error: `invalid engine response, ${error.message}`,
              },
              "parse",
            ),
          );
        }
        newline = this.buffer.indexOf("\n");
        continue;
      }

      let request = null;
      if (typeof parsed?.request_id === "string")
      {
        request = this.pending_by_request_id.get(parsed.request_id) ?? null;
        if (!request)
        {
          newline = this.buffer.indexOf("\n");
          continue;
        }
        this.remove_pending_request(request);
      }
      else
      {
        request = this.pending.shift();
        if (request)
        {
          this.pending_by_request_id.delete(request.request_id);
        }
      }

      if (request)
      {
        this.resolve_request(request, request.finish(parsed));
      }

      if (this.pending.length === 0)
      {
        this.schedule_idle_close();
      }

      newline = this.buffer.indexOf("\n");
    }
  }

  resolve_request(request, result) {
    if (request.completed)
    {
      return;
    }

    request.completed = true;
    clearTimeout(request.timer);
    request.resolve(result);
  }

  finish_request(request, result) {
    this.remove_pending_request(request);
    this.resolve_request(request, result);
  }

  remove_pending_request(request) {
    const index = this.pending.indexOf(request);
    if (index !== -1)
    {
      this.pending.splice(index, 1);
    }

    this.pending_by_request_id.delete(request.request_id);
  }

  fail_all(message) {
    const requests = this.pending.splice(0);
    this.pending_by_request_id.clear();
    for (const request of requests)
    {
      this.resolve_request(request, request.finish({ ok: false, error: message }, "socket"));
    }
  }

  close() {
    this.cancel_idle_close();
    if (this.socket && !this.socket.destroyed)
    {
      this.socket.destroy();
    }
    this.socket = null;
  }

  schedule_idle_close() {
    this.cancel_idle_close();
    if (this.idle_close_ms <= 0)
    {
      return;
    }
    this.idle_close_timer = setTimeout(() => {
      this.idle_close_timer = null;
      if (this.pending.length !== 0 || !this.socket || this.socket.destroyed)
      {
        return;
      }

      const socket = this.socket;
      this.socket = null;
      socket.destroy();
    }, this.idle_close_ms);
    this.idle_close_timer.unref?.();
  }

  cancel_idle_close() {
    if (this.idle_close_timer)
    {
      clearTimeout(this.idle_close_timer);
      this.idle_close_timer = null;
    }
  }
}
