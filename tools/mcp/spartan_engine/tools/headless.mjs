/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import fs from "node:fs/promises";
import path from "node:path";
import { z } from "zod";
import { engine, run_on_target, send_engine_command, set_engine_target } from "../core/engine_session.mjs";
import { engine_host, engine_port } from "../core/options.mjs";
import { edit_tool, read_only, register_local_tool, tool_result } from "../core/registry.mjs";
import { append_debug_log } from "../debug_log.mjs";
import { adopt_engine_process, find_engine_executable, find_free_port, read_log_lines, spawn_engine, wait_for_bridge, wait_for_exit } from "../headless.mjs";
import { engine_root, project_arguments, project_root, project_selected, startup_world, world_path as absolute_world } from "../project_paths.mjs";
import { output_schemas, structured_error } from "../schemas.mjs";

// a headless engine owned by this server, while it runs every engine tool talks to it instead of --port
// the instance outlives a server restart, the next server process with the same --port adopts it from this file
const headless_state_path = path.join(project_root, "logs", `mcp_headless_${engine_port}.json`);
let headless = null;

async function write_headless_state()
{
  if (!headless)
  {
    await fs.rm(headless_state_path, { force: true });
    return;
  }
  await fs.mkdir(path.dirname(headless_state_path), { recursive: true });
  await fs.writeFile(headless_state_path, `${JSON.stringify({
    pid: headless.child.pid,
    port: headless.port,
    executable: headless.executable,
    started_at: headless.started_at,
    project_root,
    retarget: headless.retarget,
  }, null, 2)}\n`, "utf8");
}

let headless_adoption_promise = null;

export function ensure_headless_adopted()
{
  if (!headless_adoption_promise)
  {
    headless_adoption_promise = adopt_headless().catch(async (error) =>
    {
      await append_debug_log({ type: "headless_adopt_error", source: "server", error: error?.message ?? String(error) });
    });
  }
  return headless_adoption_promise;
}

async function adopt_headless()
{
  let state;
  try
  {
    state = JSON.parse(await fs.readFile(headless_state_path, "utf8"));
  }
  catch
  {
    return;
  }
  if (project_selected && (!state.project_root || path.relative(project_root, state.project_root) !== ""))
  {
    return;
  }
  const child = adopt_engine_process(state.pid);
  if (child.exitCode !== null)
  {
    await fs.rm(headless_state_path, { force: true });
    return;
  }
  const status = await wait_for_bridge(engine_host, state.port, child, 1500);
  if (child.exitCode !== null)
  {
    await fs.rm(headless_state_path, { force: true });
    return;
  }
  if (project_selected && !status.ok)
  {
    return;
  }
  headless = { child, port: state.port, executable: state.executable, started_at: state.started_at, retarget: state.retarget !== false, adopted: true };
  if (headless.retarget)
  {
    set_engine_target(state.port);
  }
  await append_debug_log({ type: "headless_adopted", source: "server", pid: state.pid, port: state.port, bridge_ready: Boolean(status.ok) });
}

export function headless_running()
{
  return headless !== null && headless.child.exitCode === null;
}

export function headless_summary()
{
  if (!headless)
  {
    return { running: false, target_port: engine.port, default_port: engine_port };
  }
  return {
    running: headless.child.exitCode === null,
    pid: headless.child.pid,
    port: headless.port,
    executable: headless.executable,
    started_at: headless.started_at,
    exit_code: headless.child.exitCode,
    retarget: headless.retarget,
    adopted: Boolean(headless.adopted),
    target_port: engine.port,
    default_port: engine_port,
    log: path.join(project_root, "logs/log_headless.txt"),
  };
}

async function wait_for_world(world_path, timeout_ms)
{
  const wanted = absolute_world(world_path);
  const deadline = Date.now() + timeout_ms;
  while (Date.now() < deadline)
  {
    const status = await send_engine_command("engine_status");
    if (status.code === "project_mismatch") return status;
    if (status.ok && (status.ready ?? !status.loading))
    {
      const world = await send_engine_command("world_summary");
      if (world.ok && world.file_path && path.relative(wanted, absolute_world(world.file_path)) === "")
      {
        return world;
      }
    }
    await new Promise((resolve) => setTimeout(resolve, 500));
  }
  return { ok: false, error: `world ${world_path} did not finish loading within ${Math.round(timeout_ms / 1000)} s` };
}

async function stop_headless(timeout_ms = 20000)
{
  if (!headless)
  {
    return { ok: true, stopped: false, note: "no headless instance was started by this server" };
  }

  const { child, port, retarget } = headless;
  let graceful = false;
  if (child.exitCode === null)
  {
    const quit = await run_on_target(port, () => send_engine_command("engine_quit"));
    if (quit.code === "project_mismatch") return quit;
    graceful = quit.ok && await wait_for_exit(child, timeout_ms);
    if (!graceful && child.exitCode === null)
    {
      child.kill();
      await wait_for_exit(child, 5000);
    }
  }
  headless = null;
  await write_headless_state();
  if (retarget)
  {
    set_engine_target(engine_port);
  }
  return { ok: true, stopped: true, port, graceful, exit_code: child.exitCode, target_port: engine.port };
}

register_local_tool("headless_start", {
  title: "Headless Start",
  description: "Start a private headless Spartan instance (hidden window, no editor ui, no steam, no gamepads, real mouse and keyboard ignored, user settings and log.txt untouched) on a free port. By default every engine tool of this MCP server then targets it until headless_stop; this server is shared by every chat of the workspace, so pass retarget false to leave the shared target alone and address the instance with target_port (the returned port) on each call instead. It survives an MCP server restart: the next server process adopts it. Use it to run something quickly without the user's editor: load a world, set cvars, screenshot_take, input_inject, profiler_snapshot. world is an optional absolute .world path loaded before returning. The newest spartan executable at the engine root is used unless executable is given. Only one per server; its log is logs/log_headless.txt.",
  inputSchema: {
    world: z.string().min(1).optional(),
    port: z.number().int().min(1024).max(65535).optional(),
    executable: z.string().min(1).optional(),
    timeout_s: z.number().min(5).max(600).optional(),
    retarget: z.boolean().optional().describe("point this server's engine tools at the instance, default true"),
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
}, async ({ world, port, executable, timeout_s, retarget = true }) =>
{
  await ensure_headless_adopted();
  if (headless && headless.child.exitCode === null)
  {
    return tool_result({ ok: false, error: "a headless instance is already running, call headless_stop first", headless: headless_summary() });
  }
  if (world && !path.isAbsolute(world))
  {
    return tool_result(structured_error("world must be an absolute path", { code: "invalid_arguments" }));
  }

  const timeout_ms = (timeout_s ?? 180) * 1000;
  let resolved_executable;
  let resolved_port;
  let launch_world;
  try
  {
    launch_world = startup_world(world);
    resolved_executable = await find_engine_executable(engine_root, executable);
    resolved_port = port ?? await find_free_port(engine_host, 47900);
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, { code: "headless_start_failed" }));
  }

  const args = ["--headless", "--mcp-control", `--mcp-port=${resolved_port}`, "--no-steam", ...project_arguments(launch_world)];
  const child = spawn_engine(resolved_executable, project_root, args, { detached: true });
  headless = { child, port: resolved_port, executable: resolved_executable, started_at: new Date().toISOString(), retarget };
  const status = await wait_for_bridge(engine_host, resolved_port, child, timeout_ms);
  if (!status.ok)
  {
    if (child.exitCode === null)
    {
      child.kill();
    }
    headless = null;
    return tool_result({ ...status, log_tail: await read_log_lines(project_root, /error|fail/i, 20) });
  }

  await write_headless_state();
  if (retarget)
  {
    set_engine_target(resolved_port);
  }
  let world_result = null;
  if (launch_world)
  {
    world_result = await run_on_target(resolved_port, () => wait_for_world(launch_world, timeout_ms));
  }
  else if (world)
  {
    world_result = await run_on_target(resolved_port, async () =>
    {
      const load = await send_engine_command("world_load", { path: world });
      return load.ok ? await wait_for_world(world, timeout_ms) : load;
    });
  }

  return tool_result({
    ok: !world_result || Boolean(world_result.ok),
    headless: headless_summary(),
    engine: status,
    world: world_result,
  });
});

register_local_tool("headless_stop", {
  title: "Headless Stop",
  description: "Close the headless instance started by headless_start (graceful engine_quit, killed after 20 s) and point the engine tools back at the default --port instance.",
  inputSchema: {},
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
}, async () =>
{
  await ensure_headless_adopted();
  return tool_result(await stop_headless());
});

register_local_tool("headless_status", {
  title: "Headless Status",
  description: "Report whether this server started a headless instance, its pid and port, and which port the engine tools currently target.",
  inputSchema: {},
  outputSchema: output_schemas.generic,
  annotations: read_only,
}, async () =>
{
  await ensure_headless_adopted();
  return tool_result({ ok: true, ...headless_summary() });
});

register_local_tool("headless_smoke_test", {
  title: "Headless Smoke Test",
  description: "Run the engine smoke test (-ci_test) in a separate headless instance that exits when done: RHI, shaders, pipeline states, threading, a rendered emissive cube read back from the gpu, play mode restore. Returns passed, the failures from logs/ci_test.txt and the result lines from log_headless.txt. Does not touch the instance the tools target. Needs a gpu, so it is for local and self-hosted runs.",
  inputSchema: {
    executable: z.string().min(1).optional(),
    timeout_s: z.number().min(10).max(900).optional(),
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
}, async ({ executable, timeout_s }) =>
{
  let resolved_executable;
  try
  {
    resolved_executable = await find_engine_executable(engine_root, executable);
  }
  catch (error)
  {
    return tool_result(structured_error(error.message, { code: "smoke_test_failed" }));
  }

  const result_path = path.join(project_root, "logs/ci_test.txt");
  await fs.rm(result_path, { force: true });
  const started = Date.now();
  const child = spawn_engine(resolved_executable, project_root, ["--headless", "-ci_test", "--ci-exit", "--no-steam", ...project_arguments()]);
  const exited = await wait_for_exit(child, (timeout_s ?? 300) * 1000);
  if (!exited)
  {
    child.kill();
    await wait_for_exit(child, 5000);
  }

  let report = null;
  try
  {
    report = await fs.readFile(result_path, "utf8");
  }
  catch
  {
  }

  const lines = report ? report.split(/\r?\n/).filter((line) => line.length > 0) : [];
  const passed = lines[0] === "0";
  return tool_result({
    ok: passed,
    passed,
    error: passed ? undefined : (child.spawn_error ?? (!exited ? "smoke test timed out" : !report ? `engine exited with code ${child.exitCode} without writing ci_test.txt` : "smoke test failures")),
    failures: lines.slice(1),
    exit_code: child.exitCode,
    duration_s: Math.round((Date.now() - started) / 100) / 10,
    executable: resolved_executable,
    log: await read_log_lines(project_root, /PASSED|FAILED|Running:|Smoke Tests|center RGB/),
  });
});
