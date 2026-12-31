/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { edit_tool, read_only, register_local_tool, register_tool, tool_result } from "../core/registry.mjs";
import { engine_root, project_root, start_world } from "../project_paths.mjs";
import { run_vehicle_validation } from "../vehicle_validation.mjs";

register_tool(
  "vehicle_list",
  "List drivable cars in the world with occupancy, mcp control flag, view, position, and speed.",
  {},
  "vehicle_list",
  { annotations: read_only },
);

register_tool(
  "vehicle_get",
  "Read live car status: occupancy, mcp control, camera view, pedals, gear, rpm, speed, decal_count, scratch_count, and scratch receiver positions/normals. Omit id to use the occupied car or the only car in the world.",
  {
    id: z.string().optional(),
  },
  "vehicle_get",
  { annotations: read_only },
);

register_local_tool("vehicle_validate", {
  title: "Validate vehicle physics without rendering",
  description: "Test acceleration, braking, cornering and steering recovery through production C++/PhysX. Single-car runs also compare neutral coastdown and engine torque curves. Returns measurements, references and CSV paths. Requires Windows/MSVC. Use async_task_start for long runs.",
  inputSchema: {
    hz: z.number().int().min(100).max(1000).optional(),
    tire_temperature_c: z.number().min(-20).max(120).optional(),
    air_c: z.number().min(-90).max(60).optional(),
    road_c: z.number().min(-90).max(120).optional(),
    pressure_pa: z.number().min(30000).max(120000).optional(),
    wind_ms: z.array(z.number()).length(3).optional().describe("Constant world-space wind [x,y,z] in m/s, up to 100 m/s."),
    car: z.string().regex(/^[a-z0-9_]+$/).optional().describe("Optional car file stem, e.g. rubra, for a single preset with detailed telemetry and a countersteer repeat."),
    test_payload_kg: z.number().min(0).max(500).optional().describe("Use published test-car curb mass plus this payload where available. Omit for preset mass."),
    use_placard_pressures: z.boolean().optional().describe("Use documented front and rear cold inflation pressures where available. Defaults to the preset."),
    use_exported_chassis: z.boolean().optional().describe("Use the matching vehicle_export_hull snapshot from the project root for this single car. Re-export after changing the chassis."),
  },
  annotations: edit_tool,
}, async (args) => tool_result(await run_vehicle_validation(project_root, args, engine_root, start_world)));

register_tool(
  "vehicle_dyno",
  "Read or run the speed-controlled hub dyno in Dyno world. Actions: status, start, stop, select (exact catalog car name). Completed and stopped runs export CSV automatically. Gear is 1-based forward gear; no tire/roller losses or atmospheric correction.",
  {
    id: z.string().optional(),
    action: z.enum(["status", "start", "stop", "select"]).optional(),
    car: z.string().optional(),
    start_rpm: z.number().optional(),
    end_rpm: z.number().optional(),
    seconds: z.number().min(1).max(120).optional(),
    throttle: z.number().min(0).max(1).optional(),
    gear: z.number().int().min(1).optional(),
    sweep: z.boolean().optional(),
  },
  "vehicle_dyno",
  { annotations: edit_tool },
);

register_tool(
  "engine_sound_capture",
  "Record the procedural engine sound exactly as it plays, with a 10 ms control track (rpm, throttle, load, boost, fuel cut, overrun, gear). start (seconds, max 120) while a car is occupied or spectated, poll status, then save (path, .wav; writes .csv and .json beside it, relative paths resolve from the engine's working directory). Analyze with: python tools/engine_sound/analyze.py analyze <dir>. Pair with vehicle_dyno for sweeps.",
  {
    action: z.enum(["status", "start", "save"]).optional(),
    seconds: z.number().min(0.1).max(120).optional(),
    path: z.string().optional(),
    label: z.string().optional(),
  },
  "engine_sound_capture",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_enter",
  "Enter a drivable car in play mode (same as E). Enables chase cam and by default takes mcp pedal ownership so keyboard does not overwrite agent input.",
  {
    id: z.string().optional(),
    mcp_controlled: z.boolean().optional(),
  },
  "vehicle_enter",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_exit",
  "Exit the occupied car in play mode when slow enough (same as E). Clears mcp pedal ownership.",
  {
    id: z.string().optional(),
  },
  "vehicle_exit",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_spectate",
  "Watch a car someone else drives (race_driver ai, traffic) in play mode: camera, driver hud, telemetry (telemetry, default true) and engine sound follow it, the player gets no control. Leaves the driven car first. stop: true hands the camera back to the player. vehicle_set_view changes the spectated camera.",
  {
    id: z.string().optional(),
    telemetry: z.boolean().optional(),
    stop: z.boolean().optional(),
  },
  "vehicle_spectate",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_ai",
  "Hand any car to the racing ai in play mode, or tune active race drivers live. Supports difficulty tiers (rookie, club, pro, expert, senna), aggression (0..1), skill (0..1), max_speed (m/s), launch_delay, learning, verbose, stop, or all: true to update every RaceDriver live (optionally with restart: true).",
  {
    id: z.string().optional(),
    track: z.string().optional(),
    difficulty: z.enum(["rookie", "club", "pro", "expert", "senna"]).optional(),
    aggression: z.number().min(0).max(1).optional(),
    skill: z.number().min(0).max(1).optional(),
    max_speed: z.number().positive().optional(),
    launch_delay: z.number().min(0).optional(),
    learning: z.boolean().optional(),
    verbose: z.boolean().optional(),
    all: z.boolean().optional(),
    restart: z.boolean().optional(),
    stop: z.boolean().optional(),
  },
  "vehicle_ai",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_set_input",
  [
    "Set car pedals while occupied in play mode.",
    "throttle and brake are 0 to 1, steering is -1 left to 1 right, handbrake is 0 to 1.",
    "Automatically marks the car mcp_controlled so keyboard zeros do not overwrite these values.",
    "Human keyboard map for reference: Arrow Up gas, Arrow Down brake, Arrow Left/Right steer, Space handbrake, E enter/exit, V cycle view, R reset, L1/R1 shift.",
  ].join(" "),
  {
    id: z.string().optional(),
    throttle: z.number().min(0).max(1).optional(),
    brake: z.number().min(0).max(1).optional(),
    steering: z.number().min(-1).max(1).optional(),
    handbrake: z.number().min(0).max(1).optional(),
  },
  "vehicle_set_input",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_set_tire_pressure",
  "Set the cold tire pressure of a car (all four tires) in play mode, the same value as the driver hud PSI slider. Pass exactly one of psi or bar; the engine clamps to 0.05 to 4 bar (about 0.7 to 58 psi). vehicle_get reports tire_pressure_bar, tire_pressure_psi and tire_pressure_optimal_bar.",
  {
    id: z.string().optional(),
    psi: z.number().positive().optional(),
    bar: z.number().positive().optional(),
  },
  "vehicle_set_tire_pressure",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_shift",
  "Select manual or automatic shift assistance, or request up, down, or neutral in manual mode. Rejected shifts return an error; vehicle status includes manual_shifting.",
  {
    id: z.string().optional(),
    action: z.enum(["up", "down", "neutral", "manual", "automatic"]),
  },
  "vehicle_shift",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_reset",
  "Reset the car to its spawn pose and clear pedals with handbrake on. The in-game R key repairs the car in place.",
  {
    id: z.string().optional(),
  },
  "vehicle_reset",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_set_view",
  "Set or cycle the in-car camera view: chase, hood, interior (driver's eye from the .car cockpit, right click drag looks around), wheel, or cycle (same as V).",
  {
    id: z.string().optional(),
    view: z.enum(["chase", "hood", "interior", "wheel", "cycle", "next"]),
  },
  "vehicle_set_view",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_set_car",
  "Swap a car to another .car preset in place (like the car picker): car is the catalog name (e.g. Ruba) or the .car file name without extension. The catalog holds every .car next to the cars already loaded. Naming the car it already is re-reads the edited .car file from disk; reload true forces that for any car.",
  {
    id: z.string().optional(),
    car: z.string(),
    reload: z.boolean().optional(),
  },
  "vehicle_set_car",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_openings",
  "Read or drive the doors and lids a .car file declares as <opening> entries (same as O while parked in play mode). action get (default), open, close, toggle, or set with amount 0 to 1; name picks one opening (door_left, frunk, ...), default all. Openings swing over about a second while the car ticks. Returns each opening's amount and target.",
  {
    id: z.string().optional(),
    action: z.enum(["get", "open", "close", "toggle", "set"]).optional(),
    name: z.string().optional(),
    amount: z.number().min(0).max(1).optional(),
  },
  "vehicle_openings",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_export_hull",
  "Export the selected car's cooked chassis hull vertices to car_validation_hulls.csv for repeatable headless physics validation.",
  { id: z.string().optional() },
  "vehicle_export_hull",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_telemetry",
  [
    "Read the selected car's telemetry CSV from the engine working directory (binary folder when launched from there).",
    "Returns the absolute path plus the csv header and the last max_rows data rows for handling diagnosis.",
    "Not an Excel file; it is a per-physics-tick csv written while a drivable car simulates with log_to_file enabled.",
    "Set recording to start or stop export. Starting after a stop replaces the previous recording, as in the F3 dashboard.",
    "Includes a live physics_skeleton snapshot by default, even without a recording. CSV rows contain physics_skeleton_json with every assembly actor, shape, joint and corner mapping. Use small max_rows for full skeleton recordings.",
    "Set record_skeleton false before a handling run: rows shrink from over 100 KB to about 3 KB, the frame rate holds and the physics_skeleton_json column is written empty.",
  ].join(" "),
  {
    max_rows: z.number().int().min(1).max(5000).optional(),
    include_csv: z.boolean().optional(),
    include_skeleton: z.boolean().optional(),
    recording: z.boolean().optional(),
    record_skeleton: z.boolean().optional(),
  },
  "vehicle_telemetry",
  { annotations: edit_tool },
);

register_tool(
  "vehicle_maneuver",
  [
    "Play timed pedal and steering keyframes on an occupied car inside the physics step, for handling tests that repeat tick for tick.",
    "keyframes is 'time:throttle,brake,steering,handbrake' entries joined by semicolons, e.g. '0:1,0,0,0;6:0,1,0,0;10:0,0,0,1'.",
    "Each keyframe holds until the next one and the last one ends the script and stays applied, so finish on brake or handbrake.",
    "record (default true) starts a fresh telemetry csv with the script and closes it when the script ends, without the skeleton column unless record_skeleton is true.",
    "Call with only an id to poll active, time and duration. stop true cancels the script and leaves the last input applied.",
  ].join(" "),
  {
    id: z.string().optional(),
    keyframes: z.string().optional(),
    record: z.boolean().optional(),
    record_skeleton: z.boolean().optional(),
    stop: z.boolean().optional(),
  },
  "vehicle_maneuver",
  { annotations: edit_tool },
);
