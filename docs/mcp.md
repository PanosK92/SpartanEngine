# MCP bridge

Spartan can be driven from outside while it runs: AI agents, scripts and tools load worlds, create and edit entities, take screenshots, drive cars and read the profiler. Two pieces make this work:

1. A **TCP command bridge inside the engine** ([`source/mcp`](../source/mcp)).
2. A **Node MCP server** ([`tools/mcp/spartan_engine`](../tools/mcp/spartan_engine)) that exposes the bridge as Model Context Protocol tools for Cursor, Claude and other MCP clients. Its [README](../tools/mcp/spartan_engine/readme.md) is the full reference.

## Starting the bridge

```powershell
.\spartan_d3d12_development.exe --mcp-control --mcp-port=47777 --no-steam
```

| Flag | Effect |
| ---- | ------ |
| `--mcp-control` | Listen on `127.0.0.1` |
| `--mcp-port=<n>` | Port, default `47777`. Use one port per instance when several agents work at once |
| `--mcp-hidden` or `--headless` | No visible window or editor UI |

The bridge is never compiled into a packaged game.

## Connecting an MCP client

```json
{
  "mcpServers": {
    "spartan_engine": {
      "type": "stdio",
      "command": "node",
      "args": ["<repo>/tools/mcp/spartan_engine/server.mjs", "--port=47777"],
      "cwd": "<repo>/tools/mcp/spartan_engine"
    }
  }
}
```

Run `npm install` in `tools/mcp/spartan_engine` once. Server options: `--host`, `--port`, `--timeout-ms`, and `--read-only` (or `SPARTAN_MCP_READ_ONLY=1`) to block mutations.

### Tool families

| Family | Examples |
| ------ | -------- |
| Session | `ping`, `engine_status`, `context_snapshot`, `engine_ensure`, `engine_wait`, `engine_set_mode` |
| Worlds | `world_load`, `world_save`, `world_summary`, `world_raycast`, `world_set_environment` |
| Entities and components | `entity_find`, `entity_resolve`, `entity_create_primitive`, `entity_set_transform_batch`, `component_get`, `component_set` |
| Content | `mesh_generate`, `compound_create`, `material_textured_create`, `texture_generate`, `entity_create_light`, `prefab_save`, `prefab_load` |
| Roads and layout | `spline_create_road`, `spline_connect`, `spline_junction`, `district_blockout`, `city_blockout` |
| Terrain | `terrain_create` (flat terrain, built on a worker), `terrain_get`, `terrain_sculpt` (raise, lower, smooth, flatten, terrace, noise, restore, paint or erase at world points), `terrain_surface_sample`, `terrain_scatter_get`, `terrain_scatter_set` |
| Seeing | `camera_set_view`, `screenshot_take`, `screenshot_compare`, `viewpoint_save`, `viewpoint_capture`, `scene_visual_review` |
| Vehicles | `vehicle_list`, `vehicle_enter`, `vehicle_set_input`, `vehicle_telemetry`, `vehicle_validate`, `vehicle_dyno` |
| Cinematics | `sequencer_get`, `sequencer_set`, `sequencer_drive`, `sequencer_playback`, `sequencer_render` |
| Diagnostics | `console_read`, `profiler_snapshot`, `profiler_control`, `profiler_record`, `gpu_memory_snapshot`, `cvar_get`, `cvar_set`, `shader_reload` |
| Scripting | `execute_lua` runs [Luau](scripting.md#running-luau-from-tools) in edit mode. Use the `visual_script_*` commands through `engine_command` to build [visual scripts](visual_scripting.md#using-it-from-tools) |
| Headless | `headless_start`, `headless_stop`, `headless_smoke_test` run a private hidden instance |
| Escape hatch | `engine_command` sends any bridge command by name |

For a terrain brush stroke, pass `points` as alternating world X and Z coordinates. Choose `tip` from `round`, `ring` and `ridge`, or pass `stamp` with an image file path. `rotation` is in degrees. Use `step_height` with terrace and `feature_size` with noise. Paint and erase take a zero-based `layer` index and `opacity` from 0 to 1. For example, `{"mode":"paint","layer":3,"points":[0,-110,2,-108],"radius":4,"opacity":0.8}` extends the terrain example's dirt trail. Use `terrain_surface_sample` to check the dominant layer and vegetation masks, then `world_save` to keep the edit.

`search_capabilities` finds the right tool for a task. Bugs and UX improvements that agents want fixed are collected in [`advice_to_maintainers.md`](../tools/mcp/spartan_engine/advice_to_maintainers.md) (`advice_to_maintainers_read`, `advice_to_maintainers_append`, `advice_to_maintainers_resolve`).

### Record a walkthrough

On Windows, call `engine_command` with `{"command":"video_recording","args":{"action":"start"}}`. Automated recordings use the editor's game audio setting and leave the microphone and desktop audio off. Starting a recording locally with the recorder button or **F9** uses all three audio settings. Desktop audio defaults to off, the other two to on.

Use `stop` to finish and poll `status` until both `recording` and `saving` are false. The response includes `paused`, the number of `markers` and `elapsed` seconds excluding pauses. Check `error` before using the returned MP4 `path` in the project's `recordings/` folder. The recorder panel can stay closed throughout.

### Inspect a slow frame

The editor and MCP share one profiler history. `profiler_snapshot` is read-only and works in headless sessions. `profiler_control` changes the shared selection and sampling settings. Pausing the profiler leaves the simulation running.

1. Call `profiler_control` with `{"action":"start","spike_ms":35}` to sample every frame and freeze on the first frame reaching 35 ms. The profiler waits for one successor to measure overlapping GPU work.
2. Read `profiler_snapshot` with `{"history":10,"top":8,"sort":"self"}`. When `state.paused` becomes true, the selected frame is the trigger. Inspect `findings`, `lanes`, `edges` and `confidence`.
3. To compare with a typical frame, call `profiler_control` with `{"action":"pin","frame":1234}`, substituting a frame number from history. Read the snapshot again for the largest comparable increases in `passes[].delta_ms`.
4. When finished, use `unpin`, `configure` with `spike_ms` set to zero, `stop` and `resume` to remove the baseline, disarm the trigger, release continuous sampling and return to live history.

While live, the selected frame normally trails the newest capture by one frame. Pass `frame` as `"latest"` or an engine frame number to read a different capture without moving the selection. Frozen history also freezes `"latest"`. The [bridge reference](../tools/mcp/spartan_engine/readme.md#profiler) explains filtering, pagination and timing confidence.

### Working rules for agents

- DirectX 12 (`d3d12`, `spartan_d3d12_development.exe`) is the primary graphics API on Windows; use it by default for building, launching, and testing unless specifically targeting Vulkan, Metal, or WebGPU.
- Mutations require edit mode (`engine_set_mode`); camera moves also work while paused.
- Look before and after every change: frame the area with `camera_set_view` and capture with `screenshot_take`.
- Do not hand-edit `.world` files; use the bridge, then `world_save` only when the change should be kept.
- Never close an engine instance you did not start; another agent may be using it.
- MCP scratch files, screenshots (`thumbnails/`), catalogs and `viewpoints.json` live in `cache/mcp/`. On `world_save`, a referenced MCP mesh, material, texture or prefab moves into the world's asset folders. For `game.world` those folders live at the project root. For other worlds they live under `resources/<world>/`.

## Protocol

One request per line, one JSON response per line:

```
world_load path=C%3A%2Fspartan%2Fworlds%2Fempty_example.world request_id=7
{"ok":true,...,"request_id":"7"}
```

Arguments are `key=value` pairs, URL-encoded. Requests are queued and executed on the engine's main thread between frames ([`McpQueue`](../source/mcp/mcp_queue.h)), so handlers can touch the world and renderer directly. Errors return `{"ok":false,"error":"..."}`.

## Adding a command

Handlers are `std::string handler(const McpRequest& request)` returning JSON.

- **Engine commands**: add a function to [`mcp_commands.cpp`](../source/mcp/mcp_commands.cpp) and an entry in the table in `ExecuteMcpCommand`, or, for a separate module, call `RegisterMcpCommand("name", handler)` from a `Register()` function like `mcp_diagnostics::Register()` in [`mcp_commands_diagnostics.cpp`](../source/mcp/mcp_commands_diagnostics.cpp).
- **Editor commands** (panels, mesh doctor, sequencer, game build): use `editor_mcp::add("name", handler)` in [`source/editor/mcp`](../source/editor/mcp), since the engine must not depend on the editor.

A new command is callable immediately through `engine_command`. To give it a dedicated tool with a schema, register it in [`server.mjs`](../tools/mcp/spartan_engine/server.mjs) and restart the MCP server.
