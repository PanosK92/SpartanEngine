# Spartan Engine MCP

Spartan exposes engine-aware tools to MCP clients through a Node adapter and the in-engine TCP bridge.

## Procedural building blocks

`mesh_generate`, `mesh_generate_batch` and `compound_create` share the same geometry controls. Use `mesh_geometry_capabilities` for the full list and `spartan://engine/parametric-modeling` for dimensions and coordinate conventions.

- Basic solids and sheets: box/cube, plane/quad, sphere, ellipsoid, hemisphere, cylinder, cone, frustum.
- Circular construction: arc, sector, disk, ring, tube, torus, capsule and rounded cylinder.
- Custom construction: extruded and revolved profiles, lofts, swept profiles, pipes, arches, wall openings and raw vertex/index meshes.
- Composition: per-part materials and transforms, taper, bend, shell, linear/radial arrays, UV projection, and `mirror_copy: true` to retain both halves when mirroring. Mirrored copies are separate surfaces, with no welding or boolean union.

For example, `mesh_generate` with `shape: "arc", radius: 3, inner_radius: 2.7, depth: 0.4, start_degrees: 0, sweep_degrees: 180, segments: 32` and a new mesh `path` makes a capped semicircular arch in XY, extruded along Z. Use `ring` or `tube` for the Y-axis version; use `depth: 0` for a sheet. Bind the mesh with `render_set_mesh` or generate it directly as a `compound_create` part. Built-in `entity_create_primitive` names remain discoverable through `primitive_types`.

`material_textured_create` supports layered color/normal/roughness/metalness textures together with glass, emission, clearcoat, anisotropy, sheen, subsurface scattering, flakes, pearl, coat tint, and texture transforms. Its `height` is texture resolution in pixels; `displacement_height` is the material displacement multiplier. Roughness and metalness go into the maps; finish controls apply after texture binding. Use `material_set_property` and `material_set_texture` for subsequent changes or imported textures.

The shape inventory and textured-material property selection are shared in `building_blocks.mjs` by the MCP server and editor assistant. Native changes require rebuilding the engine and restarting the bridge.

## Temporal rendering diagnostics

`screenshot_sequence` captures consecutive frames of a configured sequencer camera move using the native fixed-timestep render loop with stride 1. Configure motion with `sequencer_event_add` using `position_start/end`, `look_start/end` and `ease: "linear"`; a shot runs until the next shot or the timeline end. Pause the sequencer before capture.

For example, set a two-second timeline, add a linear shot at time 0, then call `screenshot_sequence {frames: 60, fps: 60, start: 0, preroll: 1}` to capture times 0 through 59/60 seconds. For a noise baseline, keep both camera poses identical and set `max_shift: 0`. Avoid shot cuts inside a ghosting test: the sequencer resets temporal history on cuts. Prefer a private headless instance: camera and timeline time/preview are restored, but simulated world state is not rewound.

Each run creates `temporal_captures/take-*` containing PNG frames, `capture.json` (world, sequence, camera and ReSTIR settings), `temporal_report.json`, a contact sheet and the worst residual heatmap. Dropped frames and timeouts are errors. Use `async_task_start` for long runs. `screenshot_sequence_analyze {directory: "..."}` reanalyses captures without an engine connection.

Metrics use box-averaged images with a maximum dimension of 256 pixels: raw RGB mean absolute difference, translation-aligned difference/RMSE, changed-pixel fraction and estimated translation. The red heatmap shows aligned residuals at 4x intensity; excluded borders are black. `max_shift` is in analysis pixels and `threshold` is in 0-255 RGB units. A shift at the search boundary may need a wider search. Compare identical trajectories, resolution, exposure and settings between revisions. These differences do **not** isolate noise or ghosting: parallax, disocclusions, reflections, moving objects and exposure changes also contribute, and downsampling hides fine-grained noise.

## Architecture

- `server.mjs` is the MCP server used by Cursor and other MCP clients over stdio. It only wires up the process.
- `tools/` holds the tools, one file per domain. Importing a file registers its tools, and `tools/index.mjs` lists the files. `register_tool` maps a tool straight onto one engine command, `register_local_tool` runs a handler in Node.
- `core/` holds what the tools share: `options.mjs` (flags and environment), `engine_session.mjs` (which engine a call talks to), `registry.mjs` (tools and resources) and `http_transport.mjs`.
- `resources.mjs` lists the readable `spartan://` resources.
- The engine side mirrors this: `source/mcp/mcp_commands_<group>.cpp` holds one group of commands and lists them in its `Register()`.
- `assistant.mjs` is the local helper used by the in-editor Spartan AI widget.
- `assistant/` runs its Cursor agent: `run.mjs` goes through the steps in `phases.mjs`, and `commands/` answers the agent's tool calls.
- The engine bridge listens on `127.0.0.1:47777` and executes commands on the engine main thread.
- Bridge commands include request ids so clients can correlate responses and debug logs.
- The editor assistant helper listens on `127.0.0.1:47778`.
- The optional development HTTP shim listens on `127.0.0.1:8765/mcp`.

## Cursor MCP Setup

Start Spartan with the MCP bridge enabled or open the Spartan AI widget so it can start the bridge.

Example Cursor MCP entry:

```json
{
  "mcpServers": {
    "spartan_engine": {
      "type": "stdio",
      "command": "node",
      "args": [
        "C:/workspace/spartan/tools/mcp/spartan_engine/server.mjs"
      ]
    }
  }
}
```

Use `--host=127.0.0.1`, `--port=47777`, or `--timeout-ms=30000` when overriding defaults.

## Separate game checkout

By default the server uses the engine checkout for both source and content. Set `SPARTAN_PROJECT_ROOT` to the absolute game checkout or pass `--project-root=C:/workspace/game` to `server.mjs`. The command line takes precedence. The selected checkout is the working directory. It needs a local `worlds/` folder. The editor loads its `data/` directory from beside the engine executable.

Set `SPARTAN_START_WORLD=worlds/game.world` to open a project world when `engine_ensure` or `headless_start` launches an editor. An explicit `world` option overrides this default. The configured start path can be absolute or relative to the checkout and must point inside `worlds/`.

The editor executable stays at the engine root. Build intermediates live in `build/` and the source index reads from the engine checkout. Captures, `logs/`, `settings/`, `cache/` and headless session state use the selected project.

| File | `worlds/game.world` | `worlds/human_example.world` |
| --- | --- | --- |
| Companion script | `scripts/game.lua` | `resources/human_example/scripts/human_example.lua` |
| Owned meshes | `meshes/` | `resources/human_example/meshes/` |
| Timeline | `timelines/game.xml` | `timelines/human_example.xml` |

Other worlds follow the example naming pattern. Shared models and surfaces use `models/` and `surfaces/`. Terrain files live in the world's `terrain/` folder. Keep `terrain_sculpt.bin` with its world. The engine can regenerate `terrain_cache.bin`, `terrain_maps_cache.bin` and `cache/generated/<world>/`.

When attaching to an existing editor, launch it with the same `--project-root=` and match `--mcp-port=` to the server's `--port=`. Check `spartan_status` for both roots, the start world and the connected editor's world. For external projects, the bridge must report both the project root and working directory as the selected checkout.

## Read-Only Mode

Use read-only mode when an agent should inspect the engine and source without mutating the scene:

```json
{
  "mcpServers": {
    "spartan_engine": {
      "type": "stdio",
      "command": "node",
      "args": [
        "C:/workspace/spartan/tools/mcp/spartan_engine/server.mjs",
        "--read-only"
      ]
    }
  }
}
```

Environment variables also work:

- `SPARTAN_MCP_READ_ONLY=1` for `server.mjs`.
- `SPARTAN_ASSISTANT_READ_ONLY=1` for `assistant.mjs`.

Mutating tools are not registered by `server.mjs` in read-only mode. The assistant fast path also refuses mutating engine tools.

## Recommended Agent Flow

Use these first:

- `debug_log_read` after failures to inspect recent prompts, engine commands, arguments, durations, and outputs.
- `spartan_status` to check bridge, transport, read-only mode, and code index health.
- `search_capabilities` and `get_capability_details` to discover tools/resources without guessing.
- `context_snapshot` to read engine status, world summary, selection, and camera grounding in one call.
- `engine_ensure {world, mode}` for one-call session setup: it launches the newest visible build from the engine root only when nothing answers on the target port, loads the world and waits for it, and sets the mode. It never reloads the loaded world and refuses to replace a different one (a second `world_load` per session blows up GPU memory) unless it launched the engine in the same call or `force_load` is set.
- `engine_wait {until}` instead of polling: `ready`, `world`, `jobs_idle`, or `frames` (proves rendering is not stalled).
- `tool_batch {steps}` to run many tools in one call. A string argument `$<label>.<path>` or `$<index>.<path>` is replaced by a value from an earlier step's result (`$car.entity.id`, `$0.matches.0.id`); unresolved references list the keys that exist. Screenshot images from every step are returned.
- `viewpoint_save`, `viewpoint_list`, `viewpoint_delete`, and `viewpoint_capture` for named per-world cameras stored in `cache/mcp/viewpoints.json`. Capture with `label: "before"`, edit, then capture with `label: "after", compare_to: "before"` to get per-viewpoint pixel metrics and a red-on-grey diff image.
- MCP stores scratch files, thumbnails, catalogs, viewpoints and scene plans in `cache/mcp/`. On `world_save`, Spartan promotes referenced assets into the world's own folders. Run cleanup is confined to `cache/mcp/blockout/`.
- `screenshot_compare {a, b, threshold}` to prove a change is visible, or that an optimization is pixel-identical. Raise `threshold` (~24) to ignore drifting clouds and temporal noise.
- `window_restore` when `engine_status` reports `minimized`. A minimized window stops rendering; `screenshot_take` and `viewpoint_capture` now fail fast with `window_minimized` instead of waiting.
- `async_task_start`, `async_task_get`, and `async_task_list` for long-running tools that should not block the main MCP call.
- `undo_redo` for editor command-stack undo and redo.
- `entity_render_materials` before deleting/rebuilding existing geometry when materials should be preserved.
- `resource_list`, `material_get`, `material_set_property`, and `material_set_texture` for cached asset/material inspection and edits.
- `resource_load`, `resource_reload`, `resource_save`, `resource_remove`, and `material_create` for resource lifecycle work.
- `camera_set_view` and `viewport_frame` for editor camera positioning and framing.
- `input_inject` for a virtual keyboard and mouse (held keys, mouse motion spread over a duration, wheel) that never touches the OS cursor. The editor fly camera needs `Click_Right` held, e.g. `keys: ["Click_Right", "W"]`.
- Every tool takes an optional `target_port` that sends that one call to another instance without moving the server's shared target.
- `headless_start`, `headless_status`, and `headless_stop` for a private headless instance that every engine tool targets until it is stopped (`retarget: false` leaves the shared target alone, then address it with `target_port`). It survives an MCP server restart: the next server with the same `--port` adopts it from `logs/mcp_headless_<port>.json`. Also `headless_smoke_test` for the `-ci_test` suite in a throwaway headless process. The engine flag is `--headless` (hidden window, no editor ui, no steam, no gamepads, real mouse ignored, `spartan.xml`, `editor.ini` and `log.txt` untouched, log in `logs/log_headless.txt`); `engine_quit` closes headless instances only.
- Private engine builds, so a running shared exe stays untouched: `tools\premake5.exe --file=tools/premake.lua --skip-setup --build-tag=<name> vs2026 d3d12` generates `build/<name>/spartan.slnx` with its own objects, and building its development configuration writes `spartan_d3d12_<name>.exe`. DirectX 12 (`d3d12`) is the primary graphics API on Windows; pass the built exe to `headless_start` as the executable.
- `sequencer_get`, `sequencer_set`, `sequencer_playback`, `sequencer_event_add`, `sequencer_event_update`, and `sequencer_event_remove` for the editor camera cut timeline, plus `sequencer_spline_add`, `sequencer_spline_update`, and `sequencer_spline_remove` for the spline follower track, `sequencer_drive_add`, `sequencer_drive_update`, and `sequencer_drive_remove` for physically driven cars, and `sequencer_render` for fixed timestep png frame sequences. Camera shots can be animated in world, car mounted or camera car (heading) space, or use the `orbit`, `dolly_zoom` and `path` moves with an optional `blend_in` from the previous shot.
- `sequencer_race` mirrors the Sequencer **Race** menu. Use a stopped camera sequence without drive events. Save the previous take before arming again.
  To record a mixed grid, give the course up to three active children tagged `race_rival`. Name each child after its car preset. Their order sets the rival grid from the front. Empty slots use the player model. The optional `race_senna` tag on the course selects Senna difficulty for all drivers, including the player in AI mode. The take records each slot's model. Older single-model takes remain readable.
  1. Send `{"action":"arm_ai"}` before entering a four-car road race with the player seated. Recording begins on the grid and AI takes the wheel at green. Use `arm` for manual driving. Arming during a race starts immediately.
  2. Send `{"action":"replay"}` during the race to end recording and pause physics. Review also starts at the finish or 36,000 samples. Use `status` to get the duration and current camera target IDs, player first.
  3. Save with `{"action":"save","name":"airport_01"}`. Each name creates a file such as `race_airport_01.take` in the current world's resource folder. To reuse it later, load by name and enter the same event with the same car before selecting replay. Refresh target IDs after respawning.
  4. Use `{"action":"trim","offset":12,"rate":0.5}` to start at source second 12 and play at half speed. Set sequence duration separately. The last pose holds past the end. Use normal camera shots, timeline playback and frame rendering. Trim settings are session-only.
  5. Use `live` to restore the race at the point of review. AI continues through the race if it was driving. Using `live` while recording instead stops recording and releases the recording AI.

  For a standalone cutscene, bind four drivable prefab IDs to slots 0 through 3 using `<race_car slot="0" entity_id="..."/>` under `<sequencer>`. Put the recording in the cutscene world's resource folder. Add a sibling track such as `<race_take name="airport_01"><clip start="12" end="16" source="2.2" rate="1"/></race_take>`. All times are seconds. The first matching clip wins, with an exclusive end. Sequencer Play automatically starts simulation. Pause holds the shot for scrubbing. Stop rewinds and exits simulation if the sequencer started it. Keep physics drive events in a separate sequence. Recasting a slot adjusts wheel placement for the new chassis while retaining recorded trajectories, rotations and braking. It does not simulate the new vehicle's performance.

  For a moving prop, add an absolute motion segment under `<sequencer>`, e.g. `<actor_motion entity_id="42" start="0" end="5" position_start="0,30,0" position_end="0,15,150"/>`. Mark the actor dynamic. The sequencer places it before sampling the camera, holds endpoints between segments and restores its original position when preview ends. Avoid also moving it from a script or physics.

  A wet chase shot uses the replay's wheel positions, water depth and velocity to emit spray. Keep the camera behind the car and near the wake for lens drops. A cut clears the lens.

  For a close-up use a rig event with `move="portrait"`. Position and look offsets are metres relative to the player's eyes, positive Z toward the camera. An optional `anchor_entity_id` fixes the camera target and light rig to an eye-level marker so the player can turn independently. `portrait_light` controls the key and rim lights in lux. Set it to zero for natural light. The player body must be active in Play mode.

  Takes store vehicle, wheel, caliper and driver root transforms plus lamp levels. The seated pose stays frozen. Sound, particles, weather, traffic and full skeletal animation are outside the recording. Capture live footage for those effects.
- Cinematic tracks on the same timeline, all eased key curves that are restored when playback stops: `sequencer_time` (time_scale slow motion and freeze, the camera keeps moving so a freeze under an orbit is bullet time), `sequencer_audio` (per group gains, muffle, a music clip synced to the playhead in live playback, slow motion pitch, peak meters), `sequencer_world` (time of day, rain, clouds, wind, puddles), `sequencer_overlay` (fades, letterbox, title cards) and `sequencer_markers` (bpm grid and named markers). Every sequencer time argument accepts seconds, `beat:N`, `bar:N` or `marker:NAME` with an optional `+/-seconds`.
- `sequencer_capture`, `sequencer_review` and `sequencer_sample` let an agent see the cut: stills at any times (replayed at a fixed timestep, or scrubbed when there are no drives) returned as a labelled contact sheet, an in/mid/out sheet of every shot with per shot warnings, and track values at times without rendering.
- `renderer_debug_get`, `renderer_debug_set`, and `physics_state` for debug overlays and physics inspection.
- `vehicle_list`, `vehicle_get`, `vehicle_enter`, `vehicle_set_input`, `vehicle_shift`, `vehicle_set_view`, `vehicle_reset`, `vehicle_exit`, and `vehicle_telemetry` for driving cars in play mode and reading `car_telemetry.csv`.
  `vehicle_telemetry` includes a live physics skeleton; use `include_csv: false` to inspect it without scanning a recording. Full assembly snapshots are also appended to recorded CSV rows. See [schema and timing](../../car_validation/telemetry.md).
- `vehicle_validate` runs all local presets through production C++/PhysX without rendering, exporting acceleration, braking, lift-off, cornering, steering recovery and peak engine output. It requires Windows/MSVC and supports `hz` and `tire_temperature_c`; use `async_task_start` for a background run. See [vehicle validation](../../car_validation/readme.md) for test conditions, source evidence and calibration limits.
- [Profiler](#profiler) tools for frame history, CPU and GPU timings, spike capture, pass comparisons and CSV recording.
- `selection_update`, `entity_clone`, and `entity_move_index` for editor selection and hierarchy operations.
- `prefab_types`, `prefab_save`, and `prefab_load` for prefab discovery and file prefab workflows.
- `screenshot_take` when visual confirmation is useful; it can return image content after the next rendered frame.
- `camera_snapshot` before camera-relative placement.
- `world_raycast` before ground or surface-relative placement.
- `entity_resolve` before mutating a named or selected entity.
- `entity_find_by_component` when targeting all entities with a component type.
- `component_get` before `component_set`; inspect `property_metadata` and `member_metadata` for ranges, units, enum values, side effects, and read-only reasons.
- `component_set_batch` for multiple edits on one component.
- `component_action` for supported component methods before using Luau.
- `search_codebase`, then `read_source_file`, for source questions.
- `entity_create_primitive_batch` for blockouts and repeated geometry; use `execute_lua` only for focused scripts with known bindings, never for API probing.
- `entity_create_light` for every light; it fully initializes intensity (lux/lumens), range, angle, area size, shadows, and distances. Do not hand-roll lights.
- `lights_calibrate` to fix existing scene lights in one call.
- City massing: `city_blockout` / `district_blockout` (market, downtown, park, industrial, residential, parking, plaza, gas_station).
- City roads: `world_landmarks` + bounding boxes, arterial that skirts districts, spur to edges, `spline_junction`, `spline_decorate`. Use `spline_reroute` to fix existing roads that cut through buildings while keeping lights/cameras. Never triangle through landmark centers / runways.
- `entity_set_transform_batch` for repositioning many entities in one call.
- `advice_to_maintainers_append` when an engine or tool bug, a missing tool, or an awkward workflow gets in the way.

Live scene edits should route through deterministic tools when one matches. If no deterministic operation matches, the assistant falls back to the Cursor agent, which can perform the edit through the engine MCP tools. Recurring gaps worth a dedicated fast path should be reported with `advice_to_maintainers_append` (kind `ux`).

## Profiler

`profiler_snapshot` reads the same captures as the editor. The default selection usually trails the latest frame by one so both neighbours can contribute to overlap estimates. Set `frame` to `"latest"`, `"selected"` or an engine frame number for a read-only lookup. Both the selection and latest capture freeze when paused. An empty history returns `available: false`. Start sampling with `profiler_control` if needed.

- Request `history` for up to 120 recent samples in chronological order. Increase `history_offset` to skip newer samples. The ring holds up to 600 samples and may evict older frames earlier when scope counts are high.
- Use `type` (`cpu`, `gpu`, `all`), `lane` (`main`, `render`, `graphics`, `compute`, `copy`, `present`, `other`) and a case-insensitive `filter` substring to narrow scopes and passes. Findings and dependencies describe the whole frame. Use `sort` (`duration`, `self`, `timeline`) to order `time_blocks`. `top` defaults to 32, caps at 200 and accepts zero for a summary. For the next page, pass the returned `frame` and `next_offset` as `offset` with the same filters.
- `detail_limit` caps each of `findings`, `edges` and `passes`, default 12, maximum 64. Set zero to omit them. Pass totals combine calls by lane and name. The median, p95 and worst use comparable samples from the last 60 captures ending at this frame. A comparable pin puts the largest positive timing changes first. Unavailable comparisons return a null delta.
- Scope IDs are local to a frame. `origin_frame` follows work across threads. Dependency edges identify explicit cross-queue signals and waits by frame and scope ID. Times are milliseconds from the requested frame start, including negative offsets. A null `submitted_ms` means the CPU enqueue time was unavailable.
- Check `confidence` before interpreting GPU timings. `gpu_ms` merges measured GPU intervals and `gpu_span_ms` includes gaps. `overlap_valid` requires reliable consecutive samples on both sides. The uncovered interval counts gaps between measured graphics and compute work. Other GPU activity can occur there. `live_fields` identifies legacy counters that continue to update while inspecting older frames.

`profiler_control` affects the shared profiler session. `start` resumes history and requests every-frame sampling even with the editor closed. `stop` releases that request. `pause`, `resume` and `select` control the viewed frame. `pin` copies a baseline and `unpin` removes it. Use `frame` with `select` or `pin`. Use `spike_ms` with `start` or `configure` to freeze at a slow frame after one successor, or zero to disarm. `configure` accepts `interval_sec` from 0.05 to 2 when using periodic sampling. See the [spike capture walkthrough](../../../docs/mcp.md#inspect-a-slow-frame).

`profiler_record` controls an independent CSV recording. **Starting overwrites the executable directory’s profiler.csv.** Send `action` as `start`, `stop` or `status`. After stopping, wait for `stopping` to become false and check `recording_error` before reading `path`.

## Resources

The server exposes stable MCP resources:

- `spartan://engine/overview`
- `spartan://engine/edit-rules`
- `spartan://engine/component-schemas`
- `spartan://world/current`
- `spartan://console/recent`
- `spartan://source`
- `spartan://agent/advice-to-maintainers`
- `spartan://agent/debug-log`

Use `read_source_file` for actual source file contents.

## Advice To Maintainers

`advice_to_maintainers.md` is the list of things agents ask the maintainers to fix. The MCP server creates it if it is missing. It has two sections:

- `Bugs`: something behaves wrong, such as a crash, a wrong result, a misleading receipt or a rendering defect.
- `UX Improvements`: something made the work harder than it should be, such as a missing tool or argument, a slow or noisy response, or a workflow that needs a workaround.

Agents work it with three tools:

- `advice_to_maintainers_read` returns the file. Read it before reporting so an item is not added twice.
- `advice_to_maintainers_append {kind, note}` adds one dated item, `kind` is `bug` or `ux`. An item says where it happens, what goes wrong or is missing, and what would fix it.
- `advice_to_maintainers_resolve {match}` removes the one item that contains `match`, once the fix is verified.

It is not agent memory: lessons, how-tos and session notes do not belong in it. Maintainers can edit the file by hand; delete an item when it is fixed.

## Safety Rules

- Scene mutations require edit mode.
- `execute_lua` runs [Luau](../../../docs/scripting.md) in edit mode. Both `.lua` and `.luau` files use the same VM.
- Loading worlds blocks most commands until loading completes.
- World paths must be absolute `.world` paths.
- High-power or destructive tools return structured errors and partial receipts when possible.

## Troubleshooting

- If tools report `engine_timeout`, retry once, then reduce the operation size or use a batch/Luau path.
- If tools report `edit_mode_required`, switch the engine to edit mode before mutating.
- If the assistant cannot start, ensure Node.js is on `PATH` and run `npm install` in this directory.
- If the MCP port cannot bind, another Spartan instance or stale bridge may still be running.
- If source search looks stale, the index refreshes changed files on search; restart the MCP server for a full rebuild.
