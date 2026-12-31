/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { destructive_tool, edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { output_schemas } from "../schemas.mjs";

const profiler_frame = z.union([z.number().int().nonnegative(), z.enum(["selected", "latest"])]).optional();
register_tool(
  "profiler_snapshot",
  "Read the selected profiler frame, normally one behind the newest so neighbouring work can be measured. Pass frame as an engine frame number or latest to inspect without moving the editor selection. Returns per-lane timings, waits, confidence, scopes, dependencies, findings and pass costs with pinned deltas. Use profiler_control to sample consecutive frames or catch a spike.",
  {
    frame: profiler_frame,
    type: z.enum(["all", "cpu", "gpu"]).optional(),
    lane: z.enum(["main", "render", "graphics", "compute", "copy", "present", "other"]).optional(),
    filter: z.string().optional().describe("Case-insensitive scope and pass name substring"),
    sort: z.enum(["duration", "timeline", "self"]).optional(),
    top: z.number().int().nonnegative().optional().describe("Scope page size, default 32 and capped at 200. Zero skips individual scopes."),
    offset: z.number().int().nonnegative().optional().describe("Use next_offset with the same frame and filters"),
    detail_limit: z.number().int().min(0).max(64).optional().describe("Limit each of findings, edges and passes, default 12. Zero skips all three."),
    history: z.number().int().min(0).max(120).optional().describe("Number of recent frame summaries, default 0"),
    history_offset: z.number().int().nonnegative().optional().describe("Skip this many newest samples for an older history page"),
  },
  "profiler_snapshot",
  { annotations: read_only, outputSchema: output_schemas.profiler_snapshot },
);

register_tool(
  "profiler_control",
  "Control the shared profiler history without pausing the engine. Start resumes and requests every frame even with the editor closed. Stop releases that request. Pause freezes the history, resume follows live, select pauses on a frame, pin copies a baseline for pass comparisons and unpin removes it. Configure changes the spike threshold or periodic interval. CSV recording is independent.",
  {
    action: z.enum(["start", "stop", "pause", "resume", "select", "pin", "unpin", "configure"]),
    frame: profiler_frame.describe("For select or pin, defaults to selected"),
    spike_ms: z.number().nonnegative().optional().describe("For start or configure, pause at the first frame reaching this duration after collecting one successor. Zero disarms."),
    interval_sec: z.number().min(0.05).max(2).optional().describe("For configure, periodic sample interval when no every-frame request is active"),
  },
  "profiler_control",
  { annotations: edit_tool, outputSchema: output_schemas.profiler_control },
);

register_tool(
  "profiler_record",
  "Start, stop or check the engine's independent every-frame CSV profiler recording. Starting overwrites profiler.csv in the executable directory. Poll status until stopping is false and check recording_error.",
  { action: z.enum(["start", "stop", "status"]) },
  "profiler_record",
  { annotations: destructive_tool, outputSchema: output_schemas.profiler_record },
);

register_tool(
  "gpu_memory_snapshot",
  "Read the GPU memory tracker behind the editor memory viewer: device-local usage against the driver budget, totals by kind, the largest groups by resource name and the largest single allocations. Use it to find what fills VRAM.",
  {
    top: z.number().int().min(1).max(500).optional(),
    kind: z.string().optional(),
  },
  "gpu_memory_snapshot",
  { annotations: read_only },
);

register_tool(
  "renderer_debug_get",
  "Read friendly renderer debug overlay and visualization options.",
  {},
  "renderer_debug_get",
  { annotations: read_only, outputSchema: output_schemas.renderer_debug },
);

register_tool(
  "renderer_debug_set",
  "Set a friendly renderer debug overlay or visualization option.",
  {
    option: z.enum(["aabb", "volumes", "picking_ray", "grid", "transform_handle", "selection_outline", "entity_icons", "text_3d", "performance_metrics", "physics", "wireframe", "meshlet_visualize", "cluster_visualize"]),
    value: z.union([z.boolean(), z.number(), z.string()]),
  },
  "renderer_debug_set",
  { annotations: edit_tool, outputSchema: output_schemas.renderer_debug },
);
