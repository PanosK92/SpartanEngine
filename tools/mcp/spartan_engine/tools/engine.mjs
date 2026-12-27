/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { current_engine, send_engine_command } from "../core/engine_session.mjs";
import { destructive_tool, edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";
import { vector2 } from "./shapes.mjs";

register_tool("ping", "Check that the Spartan live-control endpoint is reachable.", {}, "ping", {
  annotations: read_only,
});

register_tool("engine_status", "Read editor/runtime status, frame metrics, and loading state. mode is edit, starting (play requested, entities still starting, nothing simulates yet), playing or paused. world_io is idle, loading, preparing or saving. ready is true when nothing is loading, world io is idle and play is not starting: poll ready instead of combining loading/playing.", {}, "engine_status", {
  annotations: read_only,
  outputSchema: output_schemas.engine_status,
});

register_tool("progress_snapshot", "Read the two visible loading tasks, current phases, details, elapsed time and active task count. Responds even while the main thread is busy. A null fraction means indeterminate progress.", {}, "progress_snapshot", {
  annotations: read_only,
});

register_tool(
  "engine_set_mode",
  "Set play, edit, pause, resume, or individual engine flags. Paused only exists inside play mode: pause from edit mode is rejected (play first), resume from edit enters play, and leaving play clears paused.",
  {
    mode: z.enum(["edit", "play", "pause", "resume"]).optional(),
    playing: z.boolean().optional(),
    paused: z.boolean().optional(),
    editor_visible: z.boolean().optional(),
  },
  "engine_set_mode",
  { annotations: edit_tool, outputSchema: output_schemas.engine_status },
);

register_tool(
  "undo_redo",
  "Run editor undo or redo through the command stack.",
  {
    action: z.enum(["undo", "redo"]),
  },
  "undo_redo",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool("cvar_list", "List registered console variables.", {}, "cvar_list", {
  annotations: read_only,
});

register_tool(
  "cvar_get",
  "Read a console variable by name.",
  {
    name: z.string(),
  },
  "cvar_get",
  { annotations: read_only },
);

register_tool(
  "cvar_set",
  "Set a guarded console variable by name. The change lasts for this engine session only: settings/spartan.xml keeps the value it had before the first MCP change, so nothing needs restoring. Pass persist true only when the user wants the setting kept across launches.",
  {
    name: z.string(),
    value: z.string(),
    persist: z.boolean().optional(),
  },
  "cvar_set",
  { annotations: edit_tool },
);

// per target port, so engine_wait jobs_idle can poll the reload this server started on that instance
const shader_reloads = new Map();

export async function shader_reload_status(port)
{
  const reload = shader_reloads.get(port);
  if (!reload)
  {
    return null;
  }
  const status = await send_engine_command("shader_reload", reload.name ? { name: reload.name } : {});
  if (status.ok && status.compiling === 0)
  {
    shader_reloads.delete(port);
  }
  return status;
}

register_local_tool("shader_reload", {
  title: "shader reload",
  description: "Hot reload shaders without restarting the engine. Recompiles every shader whose .hlsl file or any of its includes changed on disk since it was compiled (edit files under the repo's data/shaders, the path is returned as shader_directory). data/shaders is shared by every running instance, so pass name (file name substring, e.g. g_buffer or common_rain) to reload only your own work; force recompiles the matches even if unchanged. Compilation runs in the background: pass wait true to block until compiling is 0 (engine_wait until jobs_idle also waits for it), then read failed and console_read for compiler errors. Returns counts; list true adds the recompiled shader names. Pipelines rebuild after their shaders: wait also waits for engine_status pipelines_compiling to reach 0.",
  inputSchema: {
    name: z.string().optional(),
    force: z.boolean().optional(),
    wait: z.boolean().optional(),
    list: z.boolean().optional(),
    timeout_s: z.number().min(1).max(900).optional(),
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
  traceLocal: false,
}, async ({ name, force, wait = false, list = false, timeout_s = 300 }) =>
{
  const request = {};
  if (name !== undefined)
  {
    request.name = name;
  }
  if (force !== undefined)
  {
    request.force = force;
  }
  const port = current_engine().port;
  let result = await send_engine_command("shader_reload", request);
  if (!result.ok)
  {
    return tool_result(result);
  }
  const recompiled = result.recompiled ?? [];
  if (result.compiling > 0)
  {
    shader_reloads.set(port, { name });
  }

  const started  = Date.now();
  const deadline = started + timeout_s * 1000;
  let waited = false;
  while (wait && result.ok && result.compiling > 0 && Date.now() < deadline)
  {
    waited = true;
    await new Promise((resolve) => setTimeout(resolve, 1000));
    result = (await shader_reload_status(port)) ?? result;
  }

  // the passes create their new pipelines on the next frames and those compile in the background
  let pipelines_compiling;
  if (wait && recompiled.length > 0 && result.ok && result.compiling === 0)
  {
    waited = true;
    await new Promise((resolve) => setTimeout(resolve, 500));
    while (Date.now() < deadline)
    {
      const status = await send_engine_command("engine_status");
      pipelines_compiling = status.pipelines_compiling;
      if (!status.ok || !(pipelines_compiling > 0))
      {
        break;
      }
      await new Promise((resolve) => setTimeout(resolve, 500));
    }
  }

  const { recompiled: _, ...counts } = result;
  return tool_result({
    ...counts,
    recompiled_count: recompiled.length,
    ...(list ? { recompiled } : {}),
    ...(pipelines_compiling !== undefined ? { pipelines_compiling } : {}),
    ...(waited ? { waited_ms: Date.now() - started, timed_out: result.compiling > 0 || pipelines_compiling > 0 } : {}),
  });
});

register_tool(
  "console_read",
  "Read recent Spartan console/log output, optionally filtered by minimum severity.",
  {
    limit: z.number().int().min(1).max(500).optional(),
    minimum_type: z.enum(["info", "warning", "error"]).optional(),
  },
  "console_read",
  { annotations: read_only, outputSchema: output_schemas.console_read },
);

register_tool("context_snapshot", "Read engine status, world summary, and current selection in one native request.", {}, "context_snapshot", {
  annotations: read_only,
  outputSchema: output_schemas.context_snapshot,
});

register_tool(
  "input_inject",
  "Drive the engine with a virtual keyboard and mouse, without touching the OS cursor or other windows. keys are held for duration seconds (KeyCode names, case-insensitive: W, A, S, D, E, Q, Space, Shift_Left, Ctrl_Left, Arrow_Up, F, Click_Left, Click_Right; aliases shift, ctrl, alt, mouse_right, rmb). mouse_delta [x, y] pixels is spread evenly over duration (positive x turns right, positive y looks down; multiply by degrees_per_pixel in the result for degrees). wheel adds scroll notches once. release true clears every injected key and motion first, call it alone to stop. The editor fly camera only moves and looks while Click_Right is held, so send e.g. keys ['Click_Right', 'W'] in edit mode; in play mode the first person controller reads W/A/S/D directly. Calls return immediately with the held keys and remaining motion, poll with an empty call and use screenshot_take to see the result.",
  {
    keys: z.array(z.string()).max(16).optional(),
    duration: z.number().min(0).max(60).optional(),
    mouse_delta: vector2.optional(),
    wheel: vector2.optional(),
    release: z.boolean().optional(),
  },
  "input_inject",
  { annotations: edit_tool },
);

register_tool(
  "physics_state",
  "Inspect rigid body and vehicle physics state for one entity.",
  {
    id: z.string(),
  },
  "physics_state",
  { annotations: read_only, outputSchema: output_schemas.physics_state },
);

register_tool(
  "execute_lua",
  [
    "Run one focused Lua script inside the engine using known bindings (World, Entity, Render, Light, MeshType, LightType, ComponentType, WorldHelpers, etc.).",
    "Do not use this for API discovery, pairs/next probing, method listing, or exploratory scripts.",
    "For blockouts and repeated primitives prefer entity_create_primitive_batch; for lights prefer entity_create_light.",
    "Use this only when a native batch tool cannot express the edit. Keep the script bounded, use print(...) for diagnostics, and return a short summary string.",
  ].join(" "),
  {
    code: z.string().optional(),
    script: z.string().optional(),
  },
  "execute_lua",
  {
    annotations: destructive_tool,
    outputSchema: output_schemas.lua_result,
    map_args: (args) =>
    {
      const code = args.code ?? args.script;
      if (code === undefined)
      {
        throw new Error("missing code");
      }
      return { code };
    },
  },
);

register_tool(
  "window_restore",
  "Restore the engine window when it is minimized. A minimized window stops rendering, so screenshots, GPU timings and frame-based waits stall; engine_status reports minimized. The user may minimize an instance on purpose, so only restore one you are working in. Does nothing for headless instances.",
  {},
  "window_restore",
  { annotations: edit_tool },
);
