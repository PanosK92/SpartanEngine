#!/usr/bin/env node
/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { parametric_shapes, textured_material_scalar_keys, textured_material_scalars } from "./building_blocks.mjs";
import http from "node:http";
import { AsyncLocalStorage } from "node:async_hooks";
import fs from "node:fs/promises";
import path from "node:path";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";
import { EngineClient } from "./engine_client.mjs";
import { run_vehicle_validation } from "./vehicle_validation.mjs";
import { adopt_engine_process, find_engine_executable, find_free_port, read_log_lines, spawn_engine, wait_for_bridge, wait_for_exit } from "./headless.mjs";
import { append_debug_log, debug_log_path, read_debug_log } from "./debug_log.mjs";
import { get_shared_codebase } from "./shared_codebase.mjs";
import {
  engine_root, project_arguments, project_root,
  project_selected, startup_world, start_world, world_path as absolute_world,
} from "./project_paths.mjs";
import { component_schema_markdown, construction_grammar_guide, edit_rules, engine_overview, parametric_modeling_guide, scene_planning_guide, search_capability_catalog } from "./knowledge.mjs";
import { is_zod_schema, json_schema_from_raw_shape, normalize_result, output_schemas, parse_raw_shape, structured_error } from "./schemas.mjs";
import { advice_note_max_chars, advice_path, append_advice, ensure_advice, read_advice, resolve_advice } from "./advice_to_maintainers.mjs";
import { calibrate_existing_light } from "./light_calibration.mjs";
import { png_decode, png_encode_rgb, register_agent_toolkit } from "./agent_toolkit.mjs";
import { audit_scene_quality } from "./scene_quality.mjs";
import {
  audit_scene_layout,
  create_scene_plan,
  make_scene_plan_namespace,
  read_scene_plan,
} from "./scene_planning.mjs";
import {
  build_construction_grammar,
  construction_grammar_names,
  suggest_construction_grammars,
} from "./construction_grammar.mjs";
import {
  create_design_brief,
  design_template_names,
  suggest_scene_plan,
} from "./design_intelligence.mjs";
import {
  constrain_generated_resources,
  generated_resource_command,
  local_asset_path,
  material_file_name,
  world_resource_directory,
} from "./world_resources.mjs";
import {
  auto_register_world_asset,
  has_pending_world_asset_revision_requests,
  resolve_world_resource_directory,
  world_asset_candidate_apply,
  world_asset_candidate_discard,
  world_asset_candidate_process_requests,
  world_asset_candidate_status,
  world_asset_fork,
  world_asset_inspect,
  world_asset_load,
  world_asset_register,
  world_asset_search,
  world_material_fork,
  world_material_inspect,
  world_material_publish,
} from "./world_asset_catalog.mjs";

// The client may start us in a different checkout. Relative captures and world
// summaries use the same working directory as the selected editor.
process.chdir(project_root);

const defaults = {
  host: process.env.SPARTAN_ENGINE_HOST ?? "127.0.0.1",
  port: Number.parseInt(process.env.SPARTAN_ENGINE_PORT ?? "47777", 10),
  timeout_ms: Number.parseInt(process.env.SPARTAN_ENGINE_TOOL_TIMEOUT_MS ?? "30000", 10),
};

function read_arg(name, fallback) {
  const prefix = `--${name}=`;
  const match = process.argv.find((arg) => arg.startsWith(prefix));
  if (!match) {
    return fallback;
  }

  return match.slice(prefix.length);
}

const engine_host = read_arg("host", defaults.host);
const engine_port = Number.parseInt(read_arg("port", String(defaults.port)), 10);
const engine_timeout_ms = Number.parseInt(read_arg("timeout-ms", String(defaults.timeout_ms)), 10);
const requested_transport = read_arg("transport", "stdio");
const http_enabled = requested_transport === "http" || process.argv.includes("--http") || process.argv.some((arg) => arg.startsWith("--http-port="));
const stdio_enabled = !process.argv.includes("--no-stdio") && requested_transport !== "http";
const http_port = Number.parseInt(read_arg("http-port", process.env.SPARTAN_MCP_HTTP_PORT ?? "8765"), 10);
const read_only_mode = process.argv.includes("--read-only") || ["1", "true", "yes", "on"].includes(String(process.env.SPARTAN_MCP_READ_ONLY ?? "").toLowerCase());

if (!Number.isInteger(engine_port) || engine_port <= 0 || engine_port > 65535) {
  console.error("invalid spartan engine port");
  process.exit(1);
}

if (!Number.isInteger(engine_timeout_ms) || engine_timeout_ms <= 0) {
  console.error("invalid spartan engine timeout");
  process.exit(1);
}

if (http_enabled && (!Number.isInteger(http_port) || http_port <= 0 || http_port > 65535)) {
  console.error("invalid spartan MCP HTTP port");
  process.exit(1);
}

const engine = new EngineClient({
  host: engine_host,
  port: engine_port,
  timeout_ms: engine_timeout_ms,
  source: "server",
});

// a tool call with target_port talks to that instance without moving the shared target other chats use
const call_target = new AsyncLocalStorage();
const target_clients = new Map();

function scoped_target()
{
  const store = call_target.getStore();
  return store && store.port !== engine.port ? store : null;
}

function current_engine()
{
  return scoped_target()?.client ?? engine;
}

function target_client(port)
{
  let client = target_clients.get(port);
  if (!client)
  {
    client = new EngineClient({
      host: engine_host,
      port,
      timeout_ms: engine_timeout_ms,
      source: "server",
    });
    target_clients.set(port, client);
  }
  return client;
}

function run_on_target(port, operation)
{
  if (port === undefined || port === null)
  {
    return operation();
  }
  return call_target.run({ port, client: target_client(port), resource_directory: null }, operation);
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

const codebase = get_shared_codebase();

async function current_scene_plan_namespace() {
  const world = await send_engine_command(
    "world_summary",
  );
  return make_scene_plan_namespace({
    project_root,
    engine_host,
    engine_port: current_engine().port,
    world,
  });
}

let active_resource_directory = null;
// bumped whenever the loaded world changes, a lookup that was already in flight answers for the world that
// was loaded when it started and must not install itself over the newer one
let resource_directory_generation = 0;
let resource_directory_lookup = null;

// concurrent commands share one lookup instead of each asking the engine, and the caller uses the value it
// awaited rather than re-reading the shared one, which a world change could have cleared in the meantime
async function acquire_resource_directory()
{
  const scoped = scoped_target();
  if (scoped)
  {
    scoped.resource_directory ??= await resolve_active_resource_directory();
    return scoped.resource_directory;
  }

  if (active_resource_directory)
  {
    return active_resource_directory;
  }

  if (!resource_directory_lookup)
  {
    const generation = resource_directory_generation;
    resource_directory_lookup = resolve_active_resource_directory()
      .then((resolved) =>
      {
        if (generation === resource_directory_generation)
        {
          active_resource_directory = resolved;
        }
        return resolved;
      })
      .finally(() =>
      {
        resource_directory_lookup = null;
      });
  }

  return resource_directory_lookup;
}

async function resolve_active_resource_directory(world = null)
{
  return resolve_world_resource_directory(
    async (command, args) =>
    {
      return current_engine().command(
        command,
        args,
        engine_timeout_ms,
      );
    },
    world,
  );
}

async function send_engine_command(command, args = {}) {
  if (!scoped_target())
  {
    await ensure_headless_adopted();
  }
  let path_rewrite = null;
  if (generated_resource_command(command))
  {
    const directory =
      (await acquire_resource_directory()) ??
      world_resource_directory();
    const requested_path = args.path;
    args = constrain_generated_resources(
      command,
      args,
      directory,
    );
    if (typeof requested_path === "string" && requested_path && args.path !== requested_path.replaceAll("\\", "/"))
    {
      path_rewrite = {
        requested: requested_path,
        written: args.path,
        reason: `generated resources live in the shared ${world_resource_directory()} library, use the written path in later calls`,
      };
    }
  }
  const result = await current_engine().command(
    command,
    args,
    engine_timeout_ms,
  );
  if (path_rewrite && result && typeof result === "object")
  {
    result.path_rewritten = path_rewrite;
  }
  const scoped = scoped_target();
  if (scoped)
  {
    if (command === "world_load" || command === "world_new")
    {
      scoped.resource_directory = null;
    }
  }
  else if (command === "world_summary" && result.ok)
  {
    active_resource_directory =
      await resolve_active_resource_directory(result);
    resource_directory_generation++;
  }
  else if (
    command === "context_snapshot" &&
    result.world
  )
  {
    active_resource_directory =
      await resolve_active_resource_directory(result.world);
    resource_directory_generation++;
  }
  else if (
    command === "world_load" ||
    command === "world_new"
  )
  {
    active_resource_directory = null;
    resource_directory_generation++;
  }
  if (
    result.ok &&
    (
      command === "mesh_generate" ||
      command === "mesh_raw_create" ||
      command === "material_create" ||
      command === "material_semantic_create" ||
      command === "prefab_save" ||
      command === "texture_generate"
    )
  )
  {
    result.asset_registration =
      await auto_register_world_asset(
        project_root,
        await acquire_resource_directory(),
        command,
        args,
        result,
      );
  }
  return result;
}

let revision_request_processing = false;
let revision_request_timer = null;

function start_revision_request_timer()
{
  if (revision_request_timer || read_only_mode)
  {
    return;
  }
  revision_request_timer = setInterval(
    async () =>
    {
      if (revision_request_processing || read_only_mode)
      {
        return;
      }
      revision_request_processing = true;
      try
      {
        if (!(await has_pending_world_asset_revision_requests(project_root)))
        {
          return;
        }
        const receipt =
          await world_asset_candidate_process_requests(
            project_root,
            await acquire_resource_directory(),
          );
        for (const processed of receipt.processed ?? [])
        {
          if (!processed.ok)
          {
            await append_debug_log({
              type: "asset_revision_request",
              ...processed,
            });
            continue;
          }
          await send_engine_command(
            "asset_viewer_refresh",
            {},
          );
          await send_engine_command(
            "asset_viewer_select",
            { asset_id: processed.asset_id },
          );
        }
      }
      catch (error)
      {
        await append_debug_log({
          type: "asset_revision_request",
          ok: false,
          error: error.message,
        });
      }
      finally
      {
        revision_request_processing = false;
      }
    },
    2000,
  );
  revision_request_timer.unref?.();
}

function tool_result(result) {
  const normalized = normalize_result(result);
  return {
    structuredContent: normalized,
    content: [
      {
        type: "text",
        text: JSON.stringify(normalized),
      },
    ],
    isError: !normalized.ok,
  };
}

async function catalog_tool_result(operation)
{
  try
  {
    return tool_result(await operation);
  }
  catch (error)
  {
    return tool_result(
      structured_error(
        error.message,
        {
          code: "asset_catalog_error",
          retryable: false,
        },
      ),
    );
  }
}

const tool_registry = new Map();
const resource_registry = new Map();
const target_port_schema = z.number().int().min(1024).max(65535).optional().describe("send this call to the engine on this port (e.g. a headless_start port) instead of the server's current target");

function register_local_tool(name, config, handler) {
  if (read_only_mode && config.annotations && !config.annotations.readOnlyHint) {
    return;
  }

  // loose so args added to the engine after this server started still reach it instead of being stripped
  const input_schema = is_zod_schema(config.inputSchema)
    ? config.inputSchema
    : z.looseObject({
      ...(config.inputSchema ?? {}),
      target_port: target_port_schema,
    });
  const validated_handler = async (args) => {
    const started_at = Date.now();
    let result;
    try
    {
      const { target_port, ...tool_args } = args ?? {};
      const parsed = parse_raw_shape(
        input_schema,
        tool_args,
      );
      if (!parsed.ok)
      {
        result = tool_result(parsed.error);
      }
      else if (target_port !== undefined && !(Number.isInteger(target_port) && target_port >= 1024 && target_port <= 65535))
      {
        result = tool_result(structured_error("target_port must be an integer port between 1024 and 65535", { code: "invalid_arguments" }));
      }
      else
      {
        result = await run_on_target(target_port, () => handler(parsed.value));
        const output_schema = config.outputSchema;
        if (
          output_schema?.safeParse &&
          result?.structuredContent
        )
        {
          const output = output_schema.safeParse(
            result.structuredContent,
          );
          if (!output.success)
          {
            result = tool_result(
              structured_error(
                "tool output failed its declared schema",
                {
                  code: "invalid_tool_output",
                  retryable: false,
                },
              ),
            );
          }
        }
      }
      if (
        config.traceLocal !== false &&
        name !== "debug_log_read"
      )
      {
        await append_debug_log({
          type: "local_tool",
          source: "server",
          tool: name,
          args,
          duration_ms: Date.now() - started_at,
          ok: !result?.isError,
          result: result?.structuredContent,
        });
      }
      return result;
    }
    catch (error)
    {
      if (config.traceLocal !== false)
      {
        await append_debug_log({
          type: "local_tool",
          source: "server",
          tool: name,
          args,
          duration_ms: Date.now() - started_at,
          ok: false,
          error: error.message,
        });
      }
      throw error;
    }
  };
  const tool = {
    name,
    title: config.title ?? name.replaceAll("_", " "),
    description: config.description ?? "",
    inputSchema: input_schema,
    outputSchema: config.outputSchema,
    annotations: config.annotations,
    handler: validated_handler,
  };

  tool_registry.set(name, tool);
  server.registerTool(name, {
    title: tool.title,
    description: tool.description,
    inputSchema: input_schema,
    outputSchema: tool.outputSchema,
    annotations: tool.annotations,
  }, validated_handler);
}

function register_tool(server, name, description, schema, command, options = {}) {
  register_local_tool(name, {
    title: options.title ?? name.replaceAll("_", " "),
    description,
    inputSchema: schema,
    outputSchema: options.outputSchema ?? output_schemas.generic,
    annotations: options.annotations,
    traceLocal: false,
  }, async (args) => {
    let mapped_args = args;
    try {
      const map_args = options.map_args ?? ((value) => value);
      mapped_args = map_args(args);
    } catch (error) {
      return tool_result(structured_error(error.message, { code: "invalid_arguments" }));
    }

    const result = await send_engine_command(command, mapped_args);
    return tool_result(result);
  });
}

const async_tasks = new Map();
let next_async_task_id = 1;

function async_task_receipt(task) {
  return {
    id: task.id,
    tool: task.tool,
    status: task.status,
    started_at: task.started_at,
    completed_at: task.completed_at,
    duration_ms: task.completed_at ? task.completed_at_ms - task.started_at_ms : Date.now() - task.started_at_ms,
    is_mutating: task.is_mutating,
    is_error: task.is_error,
    result: task.result,
  };
}

function prune_async_tasks() {
  if (async_tasks.size <= 100)
  {
    return;
  }

  for (const [id, task] of async_tasks)
  {
    if (task.status === "completed" || task.status === "failed")
    {
      async_tasks.delete(id);
      if (async_tasks.size <= 100)
      {
        return;
      }
    }
  }
}

async function run_async_task(task, tool, args) {
  task.status = "running";
  try
  {
    const result = await tool.handler(args);
    task.result = normalize_result(
      result?.structuredContent ??
      {
        ok: false,
        error: "tool returned no structured result",
      },
    );
    task.is_error =
      Boolean(result?.isError) ||
      task.result.ok === false;
    task.status = task.is_error ? "failed" : "completed";
  }
  catch (error)
  {
    task.result = structured_error(error.message, { code: "async_task_failed" });
    task.is_error = true;
    task.status = "failed";
  }
  finally
  {
    task.completed_at_ms = Date.now();
    task.completed_at = new Date(task.completed_at_ms).toISOString();
    prune_async_tasks();
  }
}

const vector3 = z.array(z.number()).length(3);
const vector2 = z.array(z.number()).length(2);
const quaternion = z.array(z.number()).length(4);
const vector4 = z.array(z.number()).length(4);
const geometry_axis = z.enum(["x", "y", "z"]);
const positive_vector3 = z.array(
  z.number().positive(),
).length(3);
const scene_zone = z.object({
  name: z.string().min(1),
  purpose: z.string().min(1),
  center: vector3,
  size: positive_vector3,
});
const scene_element = z.object({
  name: z.string().min(1),
  role: z.enum([
    "surface",
    "structure",
    "route",
    "functional",
    "furnishing",
    "prop",
    "detail",
    "light",
  ]),
  zone: z.string().optional(),
  expected_size: positive_vector3.optional(),
  size_mode: z.enum([
    "individual",
    "aggregate",
  ]).optional(),
  allow_axis_permutation: z.boolean().optional(),
  size_tolerance: z.number().min(0.05).max(2).optional(),
  support: z.enum([
    "ground",
    "surface",
    "wall",
    "ceiling",
    "suspended",
    "none",
  ]),
  max_support_gap: z.number().min(0).max(10).optional(),
  max_intersection_depth: z.number().min(0).max(10).optional(),
  zone_tolerance: z.number().min(0).max(100).optional(),
  count: z.number().int().min(1).max(1000).optional(),
  clearance: z.number().min(0).max(1000).optional(),
  material_semantic: z.string().optional(),
  semantic_tags: z.array(
    z.string().min(1),
  ).max(16).optional(),
});
const scene_relationship = z.object({
  subject: z.string().min(1),
  relation: z.enum([
    "on",
    "inside",
    "connected_to",
    "separated_from",
    "aligned_with",
    "beside",
  ]),
  object: z.string().min(1),
  axis: z.enum(["x", "y", "z"]).optional(),
  tolerance: z.number().min(0).max(1000).optional(),
  min_distance: z.number().min(0).max(10000).optional(),
  max_distance: z.number().min(0).max(10000).optional(),
});
const scene_plan_input = {
  root_name: z.string().min(1),
  purpose: z.string().min(1),
  scale_reference: z.object({
    name: z.string().min(1),
    size: positive_vector3,
    rationale: z.string().min(1),
  }),
  zones: z.array(scene_zone).min(1).max(32),
  elements: z.array(scene_element).min(5).max(256),
  relationships: z.array(
    scene_relationship,
  ).max(512).optional(),
  lighting: z.object({
    intent: z.string().min(1),
    min_lights: z.number().int().min(1).max(64),
    max_lights: z.number().int().min(1).max(128).optional(),
    require_shadows: z.boolean().optional(),
  }),
  quality_goals: z.array(z.string()).max(32).optional(),
};
const numeric_array = z.array(z.number()).min(2).max(16);
const mesh_type = z.enum(["cube", "quad", "plane", "sphere", "cylinder", "cone"]);
const body_type = z.enum(["box", "sphere", "plane", "capsule", "mesh", "mesh_convex", "controller", "vehicle", "cloth"]);
const resource_type = z.enum(["all", "unknown", "texture", "audio", "material", "mesh", "cubemap", "animation", "font", "shader"]);
const material_texture_type = z.enum(["color", "albedo", "base_color", "roughness", "metalness", "metallic", "normal", "occlusion", "ao", "emission", "emissive", "height", "alpha_mask", "alpha", "packed"]);
const component_type = z.enum([
  "audio_source",
  "camera",
  "light",
  "physics",
  "render",
  "spline",
  "spline_follower",
  "terrain",
  "volume",
  "script",
  "particle_system",
  "skid_marks",
  "water",
  "traffic",
  "spawn_point",
  "car_reset",
  "text_3d",
  "pedestrians",
  "animator",
  "ragdoll",
  "navigation",
  "race_driver",
  "route_driver",
  "car_service",
  "network_sync",
  "destructible",
]);
const component_value = z.union([z.string(), z.number(), z.boolean(), numeric_array]);
const light_type = z.enum(["directional", "point", "spot", "area"]);
const entity_identity_args = {
  tags: z.array(z.string().min(1)).max(32).optional(),
  semantic_id: z.string().min(1).optional(),
  plan_element: z.string().min(1).optional(),
  semantic_tags: z.array(
    z.string().min(1),
  ).max(16).optional(),
};
const transform_space = z.enum(["local", "world"]).optional().describe("local (default) is relative to the parent, world places the entity in world space whatever its parent");
const transform_set_args = {
  id: z.string(),
  position: vector3.optional(),
  rotation: quaternion.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  space: transform_space,
};
const primitive_create_args = {
  mesh: mesh_type.optional(),
  name: z.string().optional(),
  parent_id: z.string().optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  material: z.string().optional().describe("cached material name, cached path, material file path, or default"),
  with_physics: z.boolean().optional().describe("defaults to true, set false only for intentionally non-colliding visual geometry"),
  body_type: body_type.optional(),
  physics_static: z.boolean().optional(),
  physics_kinematic: z.boolean().optional(),
  physics_mass: z.number().optional(),
  physics_friction: z.number().optional(),
  physics_restitution: z.number().optional(),
  ...entity_identity_args,
};
const light_create_args = {
  name: z.string().optional(),
  parent_id: z.string().optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  light_type: light_type.optional().describe("point, spot, area, or directional"),
  color: vector4.optional(),
  temperature: z.number().optional().describe("kelvin"),
  intensity: z.number().optional().describe("lux for directional, lumens otherwise; weak values are replaced by calibrated defaults"),
  range: z.number().optional().describe("meters, point/spot/area"),
  angle_degrees: z.number().optional().describe("spot cone degrees"),
  area_width: z.number().optional().describe("area light width in meters"),
  area_height: z.number().optional().describe("area light height in meters"),
  shadows: z.boolean().optional(),
  volumetric: z.boolean().optional().describe("deprecated compatibility argument; scattering is automatic for all lights, adjust world mist density instead"),
  draw_distance: z.number().optional(),
  shadow_distance: z.number().optional(),
  volumetric_distance: z.number().optional(),
  calibrated: z.boolean().optional().describe("default true; set false only for intentionally weak lights"),
  ...entity_identity_args,
};
const parametric_shape = z.enum(parametric_shapes);
const profile2d = z.array(
  z.array(z.number()).length(2),
).min(3).max(128);
const parametric_mesh_args = {
  shape: parametric_shape,
  radius_top: z.number().min(0).max(1000).optional().describe("frustum/cone top radius; radius is the bottom radius"),
  inner_radius: z.number().min(0).max(1000).optional().describe("arc/ring/tube inner radius; zero produces a solid sector"),
  start_degrees: z.number().min(-3600).max(3600).optional(),
  sweep_degrees: z.number().positive().max(360).optional().describe("arc sweep, default 90 degrees; ring/tube/disk/revolved_profile default 360"),
  path: z.string().describe("immutable mesh cache key, use a new path when geometry parameters change"),
  size: vector3.optional().describe("full width, height, and depth in meters"),
  opening_size: vector2.optional().describe("wall opening width and height in meters"),
  opening_center: vector2.optional().describe("wall opening center x and y in local meters"),
  openings: z.array(
    z.object({
      size: vector2,
      center: vector2,
    }),
  ).min(1).max(16).optional(),
  radius: z.number().positive().optional(),
  bevel: z.number().positive().optional(),
  segments: z.number().int().min(1).max(64).optional().describe("rounded boxes allow 1 to 16, revolved profiles allow 3 to 64"),
  profile: profile2d.optional().describe("simple counter clockwise x,y points for extrusion and sweeps (implicitly closed, do not repeat the first point) or radius,y points for revolution; any scale works, tolerances follow the profile size"),
  depth: z.number().min(0).max(1000).optional(),
  height: z.number().positive().optional(),
  major_radius: z.number().positive().optional(),
  minor_radius: z.number().positive().optional(),
  minor_segments: z.number().int().min(3).max(48).optional(),
  bevel_segments: z.number().int().min(1).max(16).optional(),
  path_points: z.array(vector3).min(2).max(64).optional(),
  loft_profiles: z.array(profile2d).min(2).max(64).optional(),
  sweep_scales: z.array(
    z.number().positive().max(100),
  ).min(2).max(64).optional(),
  sweep_twists_degrees: z.array(
    z.number().min(-3600).max(3600),
  ).min(2).max(64).optional(),
  thickness: z.number().positive().optional(),
  border: z.number().positive().optional(),
  inset: z.number().positive().optional(),
  scale_start: z.number().positive().optional(),
  scale_end: z.number().positive().optional(),
  grid_points: z.number().int().min(2).max(256).optional(),
  extent: z.number().positive().max(10000).optional(),
  petal_count: z.number().int().min(3).max(64).optional(),
  petal_segments: z.number().int().min(2).max(32).optional(),
  modifier_pivot: vector3.optional(),
  taper_axis: geometry_axis.optional(),
  taper_start: z.number().positive().max(100).optional(),
  taper_end: z.number().positive().max(100).optional(),
  bend_axis: geometry_axis.optional(),
  bend_radial_axis: geometry_axis.optional(),
  bend_degrees: z.number().min(-360).max(360).optional(),
  mirror_axis: geometry_axis.optional(),
  mirror_plane: z.number().optional(),
  mirror_copy: z.boolean().optional().describe("keep the original plus its reflection; default false reflects in place, without welding or boolean union"),
  shell_thickness: z.number().positive().max(1000).optional(),
  linear_count: z.number().int().min(1).max(128).optional(),
  linear_step: vector3.optional(),
  radial_count: z.number().int().min(1).max(128).optional(),
  radial_axis: geometry_axis.optional(),
  radial_radius: z.number().min(0).max(10000).optional(),
  radial_step_degrees: z.number().min(-360).max(360).optional(),
  uv_projection: z.enum([
    "planar",
    "box",
    "cylindrical",
  ]).optional(),
  uv_axis: geometry_axis.optional(),
  uv_scale: vector2.optional(),
  uv_offset: vector2.optional(),
  uv_split_seams: z.boolean().optional(),
  reuse_existing: z.boolean().optional().describe("load the existing path instead of validating new parameters"),
};
const { path: mesh_output_path_schema, ...compound_geometry_args } = parametric_mesh_args;
const compound_part_args = {
  ...compound_geometry_args,
  name: z.string(),
  mesh: z.string().optional().describe("cached mesh name or mesh file path"),
  shape: parametric_shape.optional(),
  mesh_path: mesh_output_path_schema.optional(),
  position: vector3.optional(),
  rotation_euler: vector3.optional(),
  scale: vector3.optional(),
  material: z.string().optional(),
  with_physics: z.boolean().optional().describe("give the part collision, static convex unless body_type or physics_static say otherwise"),
  collision: z.boolean().optional().describe("same as with_physics"),
  body_type: z.enum([
    "mesh",
    "mesh_convex",
  ]).optional(),
  physics_static: z.boolean().optional(),
  physics_kinematic: z.boolean().optional(),
  physics_mass: z.number().positive().optional(),
  physics_friction: z.number().min(0).optional(),
  physics_restitution: z.number().min(0).max(1).optional(),
};

function flatten_engine_points(value) {
  if (!Array.isArray(value))
  {
    return value;
  }
  return value.flatMap((entry) =>
    Array.isArray(entry) ? entry : [entry]
  );
}

function engine_mesh_args(args) {
  // closed outlines are implicit in the engine, a repeated first point used to be appended here
  // and was then rejected as a zero length edge, the engine now strips one if the agent sends it
  const profile = args.profile;
  let loft_profiles = args.loft_profiles;
  let loft_profile_points = args.loft_profile_points;
  if (
    Array.isArray(loft_profiles) &&
    loft_profiles.length > 0 &&
    !loft_profiles.every((entry) => Number.isFinite(entry))
  )
  {
    const flattened = loft_profiles.map((profile) =>
      flatten_engine_points(profile),
    );
    loft_profile_points = flattened[0]?.length
      ? flattened[0].length / 2
      : loft_profile_points;
    loft_profiles = flattened.flat();
  }
  return {
    ...args,
    profile: flatten_engine_points(profile),
    path_points: flatten_engine_points(args.path_points),
    loft_profiles,
    loft_profile_points,
  };
}

function safe_asset_name(value) {
  const safe = String(value ?? "part")
    .toLowerCase()
    .replace(/[^a-z0-9_-]+/g, "_")
    .replace(/^_+|_+$/g, "");
  return safe || "part";
}

function short_hash(value) {
  let hash = 2166136261;
  const text = JSON.stringify(value);
  for (let i = 0; i < text.length; i++)
  {
    hash ^= text.charCodeAt(i);
    hash = Math.imul(hash, 16777619);
  }
  return (hash >>> 0).toString(16).padStart(8, "0");
}

function is_convex_counter_clockwise(profile) {
  if (!Array.isArray(profile) || profile.length < 3)
  {
    return false;
  }
  // tolerance follows the profile size so millimeter scale parts are not read as degenerate
  let extent = 0;
  for (const point of profile)
  {
    for (const other of profile)
    {
      extent = Math.max(
        extent,
        Math.abs(point[0] - other[0]),
        Math.abs(point[1] - other[1]),
      );
    }
  }
  const epsilon = Math.max(extent, 1e-6) * 1e-4;
  const area_epsilon = epsilon * epsilon;
  let winding = 0;
  for (let index = 0; index < profile.length; index++)
  {
    const first = profile[index];
    const second = profile[
      (index + 1) % profile.length
    ];
    const third = profile[
      (index + 2) % profile.length
    ];
    const cross =
      (second[0] - first[0]) *
        (third[1] - second[1]) -
      (second[1] - first[1]) *
        (third[0] - second[0]);
    if (Math.abs(cross) <= area_epsilon)
    {
      continue;
    }
    if (cross < 0)
    {
      return false;
    }
    winding++;
  }
  return winding > 0;
}

function validate_parametric_mesh_args(args) {
  const size = args.size ?? [1, 1, 1];
  if (
    args.shape === "rounded_box" ||
    args.shape === "beveled_box"
  )
  {
    const radius = args.shape === "rounded_box"
      ? args.radius
      : args.bevel;
    const maximum_radius = Math.min(...size) * 0.5;
    if (
      radius !== undefined &&
      radius >= maximum_radius
    )
    {
      throw new Error(
        "radius must be smaller than half the smallest size component",
      );
    }
  }
  if (args.shape === "rounded_cylinder")
  {
    const radius =
      args.radius ?? Math.min(size[0], size[2]) * 0.5;
    const height = args.height ?? size[1];
    const bevel =
      args.bevel ??
      Math.min(radius, height * 0.5) * 0.15;
    const segments = args.segments ?? 24;
    if (
      bevel >= radius ||
      bevel * 2 >= height ||
      segments < 3
    )
    {
      throw new Error(
        "rounded_cylinder requires bevel below radius and half height, with at least 3 segments",
      );
    }
  }
  if (args.shape === "inset_panel")
  {
    const border =
      args.border ?? Math.min(size[0], size[1]) * 0.1;
    const bevel =
      args.bevel ?? Math.min(...size) * 0.08;
    if (
      border * 2 >= Math.min(size[0], size[1]) ||
      bevel >= Math.min(...size) * 0.5
    )
    {
      throw new Error(
        "inset_panel border must fit the face and bevel must be below half the smallest size component",
      );
    }
  }
  if (
    args.shape === "tapered_extrusion" &&
    !is_convex_counter_clockwise(args.profile)
  )
  {
    throw new Error(
      "tapered_extrusion requires a convex counter clockwise profile",
    );
  }
  if (args.shape === "wall_openings")
  {
    if (!args.openings)
    {
      throw new Error(
        "wall_openings requires at least one opening",
      );
    }
    args.opening_count = args.openings.length;
    args.opening_sizes = args.openings.flatMap(
      (opening) => opening.size,
    );
    args.opening_centers = args.openings.flatMap(
      (opening) => opening.center,
    );
  }
  if (args.shape === "loft")
  {
    if (
      !args.path_points ||
      !args.loft_profiles ||
      args.path_points.length !== args.loft_profiles.length
    )
    {
      throw new Error(
        "loft requires one profile for every path point",
      );
    }
    const point_count = args.loft_profiles[0].length;
    if (
      args.loft_profiles.some((profile) =>
        profile.length !== point_count,
      )
    )
    {
      throw new Error(
        "all loft profiles must have the same point count",
      );
    }
    args.loft_profile_points = point_count;
  }
  if (
    args.sweep_scales &&
    args.sweep_scales.length !== args.path_points?.length
  )
  {
    throw new Error(
      "sweep_scales must match path_points",
    );
  }
  if (
    args.sweep_twists_degrees &&
    args.sweep_twists_degrees.length !==
      args.path_points?.length
  )
  {
    throw new Error(
      "sweep_twists_degrees must match path_points",
    );
  }
  if (
    args.shape === "rounded_box" &&
    args.segments !== undefined &&
    args.segments > 16
  )
  {
    throw new Error(
      "rounded_box segments must be between 1 and 16",
    );
  }
  if (
    args.shape === "revolved_profile" &&
    args.segments !== undefined &&
    args.segments < 3
  )
  {
    throw new Error(
      "revolved_profile segments must be between 3 and 64",
    );
  }
  if (
    (
      args.shape === "extruded_profile" ||
      args.shape === "revolved_profile" ||
      args.shape === "curved_profile" ||
      args.shape === "tapered_extrusion"
    ) &&
    !args.profile
  )
  {
    throw new Error(
      `${args.shape} requires a profile`,
    );
  }
  if (
    (
      args.shape === "pipe" ||
      args.shape === "curved_profile" ||
      args.shape === "loft"
    ) &&
    !args.path_points
  )
  {
    throw new Error(
      `${args.shape} requires path_points`,
    );
  }
  if (
    args.shape === "capsule" &&
    args.segments !== undefined &&
    (args.segments < 4 || args.segments > 48)
  )
  {
    throw new Error(
      "capsule segments must be between 4 and 48",
    );
  }
  if (
    (
      args.shape === "pipe" ||
      args.shape === "curved_profile"
    ) &&
    args.segments !== undefined &&
    (args.segments < 3 || args.segments > 32)
  )
  {
    throw new Error(
      "sweep segments must be between 3 and 32",
    );
  }
  if (
    (args.linear_count ?? 1) > 1 &&
    !args.linear_step
  )
  {
    throw new Error(
      "linear_count greater than one requires linear_step",
    );
  }
  if (
    args.bend_degrees !== undefined &&
    args.bend_axis &&
    args.bend_radial_axis &&
    args.bend_axis === args.bend_radial_axis
  )
  {
    throw new Error(
      "bend_axis and bend_radial_axis must differ",
    );
  }
  if (
    args.uv_scale?.some((value) =>
      value === 0,
    )
  )
  {
    throw new Error(
      "uv_scale components cannot be zero",
    );
  }
}

function srgb_to_linear(color) {
  return color.map((value, index) => {
    if (index === 3)
    {
      return value;
    }
    return value <= 0.04045
      ? value / 12.92
      : ((value + 0.055) / 1.055) ** 2.4;
  });
}

const semantic_material = z.enum([
  "painted_wall",
  "paint",
  "wood",
  "black_plastic",
  "fabric",
  "metal",
  "chrome",
  "glass",
  "screen",
  "screen_on",
  "emissive",
  "concrete",
  "asphalt",
  "masonry",
  "rubber",
  "road_paint",
  "painted_metal",
]);

const palette_themes = {
  cozy: {
    painted_wall: [0.58, 0.68, 0.48, 1],
    paint: [0.72, 0.48, 0.3, 1],
    wood: [0.46, 0.24, 0.1, 1],
    fabric: [0.72, 0.56, 0.42, 1],
    metal: [0.58, 0.54, 0.48, 1],
    screen: [0.015, 0.02, 0.028, 1],
    screen_on: [0.16, 0.48, 0.92, 1],
    emissive: [1, 0.72, 0.38, 1],
  },
  neutral: {
    painted_wall: [0.72, 0.72, 0.68, 1],
    paint: [0.5, 0.52, 0.55, 1],
    wood: [0.38, 0.24, 0.14, 1],
    fabric: [0.52, 0.54, 0.58, 1],
    metal: [0.62, 0.64, 0.68, 1],
    screen: [0.012, 0.016, 0.022, 1],
    screen_on: [0.2, 0.55, 0.95, 1],
    emissive: [0.9, 0.92, 1, 1],
  },
  cool: {
    painted_wall: [0.42, 0.58, 0.72, 1],
    paint: [0.24, 0.42, 0.72, 1],
    wood: [0.32, 0.25, 0.2, 1],
    fabric: [0.38, 0.5, 0.68, 1],
    metal: [0.56, 0.64, 0.72, 1],
    screen: [0.008, 0.014, 0.026, 1],
    screen_on: [0.08, 0.62, 1, 1],
    emissive: [0.55, 0.78, 1, 1],
  },
  vibrant: {
    painted_wall: [0.38, 0.7, 0.48, 1],
    paint: [0.9, 0.22, 0.16, 1],
    wood: [0.5, 0.2, 0.06, 1],
    fabric: [0.72, 0.28, 0.68, 1],
    metal: [0.7, 0.72, 0.76, 1],
    screen: [0.01, 0.012, 0.022, 1],
    screen_on: [0.12, 0.8, 1, 1],
    emissive: [1, 0.35, 0.08, 1],
  },
  industrial: {
    painted_wall: [0.48, 0.5, 0.48, 1],
    paint: [0.82, 0.48, 0.08, 1],
    wood: [0.28, 0.18, 0.1, 1],
    fabric: [0.26, 0.3, 0.32, 1],
    metal: [0.48, 0.52, 0.56, 1],
    screen: [0.008, 0.012, 0.016, 1],
    screen_on: [0.12, 0.68, 0.9, 1],
    emissive: [1, 0.58, 0.18, 1],
  },
  retail: {
    painted_wall: [0.78, 0.76, 0.7, 1],
    paint: [0.12, 0.48, 0.72, 1],
    wood: [0.52, 0.32, 0.16, 1],
    fabric: [0.62, 0.56, 0.48, 1],
    metal: [0.66, 0.68, 0.7, 1],
    screen: [0.012, 0.016, 0.022, 1],
    screen_on: [0.16, 0.72, 1, 1],
    emissive: [0.96, 0.78, 0.42, 1],
  },
  aviation: {
    painted_wall: [0.62, 0.66, 0.68, 1],
    paint: [0.1, 0.32, 0.58, 1],
    wood: [0.32, 0.24, 0.18, 1],
    fabric: [0.28, 0.36, 0.44, 1],
    metal: [0.58, 0.64, 0.7, 1],
    screen: [0.006, 0.014, 0.022, 1],
    screen_on: [0.08, 0.7, 1, 1],
    emissive: [0.9, 0.76, 0.34, 1],
  },
};

const semantic_finish_rules = {
  painted_wall: {
    roughness: 0.78,
    metalness: 0,
  },
  paint: {
    roughness: 0.42,
    metalness: 0.05,
    clearcoat: 0.18,
  },
  wood: {
    roughness: 0.62,
    metalness: 0,
  },
  black_plastic: {
    roughness: 0.48,
    metalness: 0,
  },
  fabric: {
    roughness: 0.9,
    metalness: 0,
    sheen: 0.25,
  },
  metal: {
    roughness: 0.34,
    metalness: 0.9,
  },
  chrome: {
    roughness: 0.12,
    metalness: 1,
  },
  glass: {
    roughness: 0.08,
    metalness: 0,
  },
  screen: {
    roughness: 0.2,
    metalness: 0.05,
  },
  screen_on: {
    roughness: 0.16,
    metalness: 0.05,
  },
  emissive: {
    roughness: 0.28,
    metalness: 0,
  },
  concrete: {
    roughness: 0.86,
    metalness: 0,
  },
  asphalt: {
    roughness: 0.92,
    metalness: 0,
  },
  masonry: {
    roughness: 0.82,
    metalness: 0,
  },
  rubber: {
    roughness: 0.76,
    metalness: 0,
  },
  road_paint: {
    roughness: 0.58,
    metalness: 0,
  },
  painted_metal: {
    roughness: 0.38,
    metalness: 0.62,
    clearcoat: 0.12,
  },
};

const server = new McpServer({
  name: "spartan-engine",
  version: "0.1.0",
});

const read_only = {
  readOnlyHint: true,
  destructiveHint: false,
  idempotentHint: true,
  openWorldHint: false,
};

const edit_tool = {
  readOnlyHint: false,
  destructiveHint: false,
  idempotentHint: false,
  openWorldHint: true,
};

const destructive_tool = {
  readOnlyHint: false,
  destructiveHint: true,
  idempotentHint: false,
  openWorldHint: true,
};

register_local_tool("async_task_start", {
  title: "async task start",
  description: "Start a registered Spartan MCP tool in the background and return a task id for polling.",
  inputSchema: {
    tool: z.string(),
    args: z.record(z.string(), z.any()).optional(),
    arguments: z.record(z.string(), z.any()).optional().describe("alias of args"),
  },
  outputSchema: output_schemas.async_task,
}, async ({ tool: requested_tool, args: direct_args, arguments: alias_args }) => {
  if (direct_args && alias_args)
  {
    return tool_result(structured_error("pass the tool arguments as args or arguments, not both", { code: "invalid_arguments" }));
  }
  const args = direct_args ?? alias_args ?? {};
  const tool = requested_tool.trim();
  if (!tool)
  {
    return tool_result(
      structured_error(
        "async task tool is required",
        {
          code: "invalid_arguments",
        },
      ),
    );
  }
  if (
    [
      "async_task_start",
      "async_task_get",
      "async_task_list",
    ].includes(tool)
  )
  {
    return tool_result(
      structured_error(
        "async task tools cannot start themselves",
        {
          code: "invalid_arguments",
        },
      ),
    );
  }

  const target = tool_registry.get(tool);
  if (!target)
  {
    return tool_result(
      structured_error(
        `unknown async task tool ${tool}`,
        {
          code: "target_resolution_failed",
        },
      ),
    );
  }

  const parsed = parse_raw_shape(target.inputSchema, args);
  if (!parsed.ok)
  {
    return tool_result(parsed.error);
  }

  const started_at_ms = Date.now();
  const task = {
    id: `task_${next_async_task_id++}`,
    tool,
    status: "queued",
    started_at_ms,
    started_at: new Date(started_at_ms).toISOString(),
    completed_at_ms: null,
    completed_at: null,
    is_mutating:
      target.annotations?.readOnlyHint !== true,
    is_error: false,
    result: null,
  };
  async_tasks.set(task.id, task);
  void run_async_task(task, target, parsed.value);

  return tool_result({
    ok: true,
    task: async_task_receipt(task),
  });
});

register_local_tool("async_task_get", {
  title: "async task get",
  description: "Read the current status and result of an async Spartan MCP task.",
  inputSchema: {
    id: z.string(),
  },
  outputSchema: output_schemas.async_task,
  annotations: read_only,
}, async ({ id }) => {
  const task = async_tasks.get(id);
  if (!task)
  {
    return tool_result(structured_error("async task not found", { code: "target_resolution_failed" }));
  }

  return tool_result({
    ok: true,
    task: async_task_receipt(task),
  });
});

register_local_tool("async_task_list", {
  title: "async task list",
  description: "List recent async Spartan MCP tasks.",
  inputSchema: {},
  outputSchema: output_schemas.async_task_list,
  annotations: read_only,
}, async () => {
  return tool_result({
    ok: true,
    tasks: [...async_tasks.values()].map((task) => async_task_receipt(task)),
  });
});

register_local_tool("spartan_status", {
  title: "Spartan Status",
  description: "Return Spartan MCP bridge, engine, and codebase-index status.",
  inputSchema: {},
  outputSchema: output_schemas.spartan_status,
  annotations: read_only,
}, async () => {
  const engine_status = await send_engine_command("engine_status");
  const transport =
    stdio_enabled && http_enabled ? "stdio+http" :
    http_enabled ? "http" :
    "stdio";
  return tool_result({
    ok: engine_status.code !== "project_mismatch",
    server: "spartan-engine",
    transport,
    http_endpoint: http_enabled ? `http://127.0.0.1:${http_port}/mcp` : null,
    engine_root,
    project_root,
    start_world,
    engine_host,
    engine_port: current_engine().port,
    default_engine_port: engine_port,
    headless: headless_summary(),
    read_only_mode,
    engine: engine_status,
    codebase: codebase.status(),
    features: {
      bridge_request_ids: true,
      async_task_reporting: true,
    },
    async_tasks: {
      total: async_tasks.size,
      active: [...async_tasks.values()].filter((task) => task.status === "queued" || task.status === "running").length,
    },
  });
});

register_local_tool("search_codebase", {
  title: "Search Codebase",
  description: "Search Spartan source code using a local keyword index. Use this for source questions instead of filesystem tools.",
  inputSchema: {
    query: z.string(),
    top_k: z.number().int().min(1).max(25).optional(),
  },
  outputSchema: output_schemas.search_codebase,
  annotations: read_only,
}, async ({ query, top_k }) => {
  if (!query?.trim()) {
    return tool_result(structured_error("query is required", { code: "invalid_arguments" }));
  }

  const results = await codebase.search(query, top_k ?? 8);
  return tool_result({
    ok: true,
    ready: codebase.status().ready,
    query,
    results,
  });
});

register_local_tool("read_source_file", {
  title: "Read Source File",
  description: "Read a validated Spartan source file by project-relative path and optional line range.",
  inputSchema: {
    path: z.string(),
    start_line: z.number().int().min(1).optional(),
    line_count: z.number().int().min(1).max(400).optional(),
  },
  outputSchema: output_schemas.read_source_file,
  annotations: read_only,
}, async ({ path, start_line, line_count }) => {
  try {
    const file = await codebase.read_file(path, {
      start_line: start_line ?? 1,
      line_count: line_count ?? 160,
    });
    return tool_result({
      ok: true,
      ...file,
    });
  } catch (error) {
    return tool_result(structured_error(error.message, {
      code: "source_read_failed",
      suggested_action: "use search_codebase first and pass a returned project-relative path",
    }));
  }
});

register_local_tool("search_capabilities", {
  title: "Search Capabilities",
  description: "Search Spartan MCP tools and resources by natural language. Use this before guessing tool names.",
  inputSchema: {
    query: z.string().optional(),
    limit: z.number().int().min(1).max(25).optional(),
  },
  outputSchema: output_schemas.search_capabilities,
  annotations: read_only,
}, async ({ query, limit }) => {
  return tool_result({
    ok: true,
    query: query ?? "",
    matches: search_capability_catalog(tool_registry, resource_registry, query ?? "", limit ?? 8),
  });
});

register_local_tool("get_capability_details", {
  title: "Get Capability Details",
  description: "Return full schema and metadata for one Spartan MCP tool or resource.",
  inputSchema: {
    name: z.string(),
  },
  outputSchema: output_schemas.get_capability_details,
  annotations: read_only,
}, async ({ name }) => {
  const tool = tool_registry.get(name);
  if (tool) {
    return tool_result({
      ok: true,
      name,
      kind: "tool",
      tool: {
        name: tool.name,
        title: tool.title,
        description: tool.description,
        inputSchema: json_schema_from_raw_shape(tool.inputSchema),
        outputSchema: json_schema_from_raw_shape(tool.outputSchema),
        annotations: tool.annotations,
      },
    });
  }

  const resource = resource_registry.get(name) ?? [...resource_registry.values()].find((entry) => entry.uri === name);
  if (resource) {
    return tool_result({
      ok: true,
      name: resource.name,
      kind: "resource",
      resource,
    });
  }

  return tool_result(structured_error(`unknown capability: ${name}`, {
    code: "unknown_capability",
    suggested_action: "call search_capabilities with a natural language query",
  }));
});

register_local_tool("advice_to_maintainers_read", {
  title: "Advice To Maintainers Read",
  description: "Read advice_to_maintainers.md, the list of engine and MCP bugs and UX improvements that agents have asked the maintainers to fix. Read it before reporting so the same item is not added twice. It is not agent memory and holds no how-tos.",
  inputSchema: {},
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: read_only,
}, async () => {
  return tool_result({
    ok: true,
    path: advice_path,
    advice: await read_advice(),
  });
});

register_local_tool("advice_to_maintainers_append", {
  title: "Advice To Maintainers Append",
  description: `Report one thing you want the maintainers to fix. kind 'bug' is something that behaves wrong (a crash, a wrong result, a misleading receipt, a rendering defect); kind 'ux' is something that made the work harder than it should be (a missing tool or argument, a slow or noisy response, a workflow that needs a workaround). Write one item under ${advice_note_max_chars} chars: where it happens, what goes wrong or is missing, and what would fix it. Today's date is added. Not for lessons, how-tos or session notes. Returns a receipt, not the whole file.`,
  inputSchema: {
    kind: z.enum(["bug", "ux"]),
    note: z.string(),
  },
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: edit_tool,
}, async ({ kind, note }) => {
  try {
    return tool_result({
      ok: true,
      path: advice_path,
      ...(await append_advice(kind, note)),
    });
  } catch (error) {
    return tool_result(structured_error(error.message, {
      code: "advice_to_maintainers_update_failed",
      suggested_action: "pass kind 'bug' or 'ux' and one short note, then retry",
    }));
  }
});

register_local_tool("advice_to_maintainers_resolve", {
  title: "Advice To Maintainers Resolve",
  description: "Remove one item from advice_to_maintainers.md once it is fixed and you have verified the fix. match is text that appears in exactly one item.",
  inputSchema: {
    match: z.string(),
  },
  outputSchema: output_schemas.advice_to_maintainers,
  annotations: edit_tool,
}, async ({ match }) => {
  try {
    return tool_result({
      ok: true,
      path: advice_path,
      ...(await resolve_advice(match)),
    });
  } catch (error) {
    return tool_result(structured_error(error.message, {
      code: "advice_to_maintainers_update_failed",
      suggested_action: "call advice_to_maintainers_read and pass text that appears in exactly one item",
    }));
  }
});

register_local_tool("engine_command", {
  title: "Engine Command",
  description: "Send any native engine bridge command by name with an args object. Use it for commands added to the engine after this MCP server started (they have no dedicated tool until Cursor respawns the server), or when a dedicated tool is missing an argument. Prefer the dedicated tool when one exists.",
  inputSchema: {
    command: z.string().min(1),
    args: z.record(z.string(), z.any()).optional(),
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
  traceLocal: false,
}, async ({ command, args }) => {
  return tool_result(await send_engine_command(command, args ?? {}));
});

// a headless engine owned by this server, while it runs every engine tool talks to it instead of --port
// the instance outlives a server restart, the next server process with the same --port adopts it from this file
const headless_state_path = path.join(project_root, "logs", `mcp_headless_${engine_port}.json`);
let headless = null;

function set_engine_target(port)
{
  engine.close();
  engine.port = port;
  active_resource_directory = null;
  resource_directory_generation++;
}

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

function ensure_headless_adopted()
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

function headless_summary()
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
}, async ({ world, port, executable, timeout_s, retarget = true }) => {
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
}, async () => {
  await ensure_headless_adopted();
  return tool_result(await stop_headless());
});

register_local_tool("headless_status", {
  title: "Headless Status",
  description: "Report whether this server started a headless instance, its pid and port, and which port the engine tools currently target.",
  inputSchema: {},
  outputSchema: output_schemas.generic,
  annotations: read_only,
}, async () => {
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
}, async ({ executable, timeout_s }) => {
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

register_local_tool("debug_log_read", {
  title: "Debug Log Read",
  description: "Read recent Spartan MCP debug trace entries, including assistant prompts and engine command results.",
  inputSchema: {
    limit: z.number().int().min(1).max(500).optional(),
  },
  outputSchema: output_schemas.debug_log,
  annotations: read_only,
}, async ({ limit }) => {
  return tool_result({
    ok: true,
    path: debug_log_path,
    log: await read_debug_log(limit ?? 80),
  });
});

register_tool(server, "ping", "Check that the Spartan live-control endpoint is reachable.", {}, "ping", {
  annotations: read_only,
});

register_tool(server, "engine_status", "Read editor/runtime status, frame metrics, and loading state. mode is edit, starting (play requested, entities still starting, nothing simulates yet), playing or paused. world_io is idle, loading, preparing or saving. ready is true when nothing is loading, world io is idle and play is not starting: poll ready instead of combining loading/playing.", {}, "engine_status", {
  annotations: read_only,
  outputSchema: output_schemas.engine_status,
});

register_tool(server, "progress_snapshot", "Read the two visible loading tasks, current phases, details, elapsed time and active task count. Responds even while the main thread is busy. A null fraction means indeterminate progress.", {}, "progress_snapshot", {
  annotations: read_only,
});

const profiler_frame = z.union([z.number().int().nonnegative(), z.enum(["selected", "latest"])]).optional();
register_tool(
  server,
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
  server,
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
  server,
  "profiler_record",
  "Start, stop or check the engine's independent every-frame CSV profiler recording. Starting overwrites profiler.csv in the executable directory. Poll status until stopping is false and check recording_error.",
  { action: z.enum(["start", "stop", "status"]) },
  "profiler_record",
  { annotations: destructive_tool, outputSchema: output_schemas.profiler_record },
);

register_tool(
  server,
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
  server,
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
  server,
  "undo_redo",
  "Run editor undo or redo through the command stack.",
  {
    action: z.enum(["undo", "redo"]),
  },
  "undo_redo",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(server, "cvar_list", "List registered console variables.", {}, "cvar_list", {
  annotations: read_only,
});

register_tool(
  server,
  "cvar_get",
  "Read a console variable by name.",
  {
    name: z.string(),
  },
  "cvar_get",
  { annotations: read_only },
);

register_tool(
  server,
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

async function shader_reload_status(port)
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
}, async ({ name, force, wait = false, list = false, timeout_s = 300 }) => {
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
  server,
  "terrain_create",
  "Create a flat terrain in edit mode, the same start as Create flat terrain in the Terrain panel: a Terrain entity centered on the origin with resolution samples per axis, scale meters apart (size = (resolution - 1) * scale), at sea_level. Set scale, density and tile_count here, they only apply when the surface is built. The default scatter layers plant trees, rocks and grass over the whole surface, pass spawn_props false for bare ground. Fails when the world already has a terrain unless replace is true, which starts it over flat and drops its sculpt layer. The surface builds in the background (the first one loads every scatter mesh, about half a minute): poll terrain_get until has_heightfield is true and generating is false, then shape it with terrain_sculpt.",
  {
    resolution: z.number().int().min(2).max(4096).optional().describe("samples per axis, default 128"),
    scale: z.number().int().min(1).max(1000).optional().describe("meters between samples, default 25"),
    density: z.number().int().min(1).max(16).optional(),
    tile_count: z.number().int().min(1).max(64).optional().describe("tiles per axis, default 16"),
    sea_level: z.number().optional(),
    spawn_props: z.boolean().optional(),
    replace: z.boolean().optional(),
    name: z.string().optional(),
  },
  "terrain_create",
  { annotations: edit_tool },
);

register_tool(
  server,
  "terrain_get",
  "Read the terrain state: whether it has a surface or is still generating, samples per axis, scale, density, tile_count, size in meters, sea level and how many sculpt tiles carry brush work. id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_get",
  { annotations: read_only },
);

register_tool(
  server,
  "terrain_sculpt",
  "Sculpt the terrain in edit mode with the brush of the Terrain panel, one dab per point. points is a flat world space x,z list. mode raise or lower moves the ground by amount meters at the center of each dab, flatten pulls it to target_height (amount 10 is all the way, less is partial), smooth averages neighbours (amount 0 to 1, use repeat for more). radius is in meters and should span several samples (see scale in the result), falloff 0 is a hard stamp and 1 fades to the center. repeat applies the whole list again. Terrace pulls heights to multiples of step_height. Paint and erase edit the selected ground layer mask at the given opacity. World saves include both sculpt and paint edits. Returns the height at each point afterwards.",
  {
    id: z.string().optional(),
    mode: z.enum(["raise", "lower", "smooth", "flatten", "terrace", "noise", "restore", "paint", "erase"]).optional(),
    layer: z.number().int().min(0).max(7).optional().describe("enabled ground layer for paint or erase"),
    opacity: z.number().min(0).max(1).optional(),
    tip: z.enum(["round", "ring", "ridge"]).optional(),
    rotation: z.number().optional().describe("tip angle in degrees"),
    stamp: z.string().optional().describe("image file to use as the brush tip"),
    feature_size: z.number().positive().optional().describe("noise wavelength in meters"),
    step_height: z.number().positive().optional().describe("vertical terrace interval in meters"),
    points: z.array(z.number()).min(2).max(4096),
    radius: z.number().positive().optional().describe("meters, default 50"),
    amount: z.number().optional().describe("default 5"),
    falloff: z.number().min(0).max(1).optional().describe("default 0.5"),
    target_height: z.number().optional(),
    repeat: z.number().int().min(1).max(256).optional(),
  },
  "terrain_sculpt",
  {
    annotations: edit_tool,
    map_args: (args) => ({ ...args, points: args.points.join(",") }),
  },
);

register_tool(
  server,
  "terrain_scatter_get",
  "Read the terrain scatter layers (vegetation, rocks, grass: up to 12 slots) with every attribute exactly as the world file stores them in <terrain><scatter><layer>, plus instance_count and coverage from the last scatter. kind 0 mesh (placed entities), 1 grass and 2 detail (gpu rings). id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_scatter_get",
  { annotations: read_only },
);

register_tool(
  server,
  "terrain_scatter_set",
  "Edit one terrain scatter layer in edit mode. layer is the slot index or layer name, values maps attribute names from terrain_scatter_get to new values (e.g. {density: 600, render_distance: 2400, enabled: true}). Grass/detail layers update instantly; mesh layers start a background rescatter that re-rolls every mesh layer (poll terrain_scatter_get until mesh_rescatter_running is false, then screenshot). rescatter false only stores the values. world_save persists them.",
  {
    id: z.string().optional(),
    layer: z.union([z.number().int().min(0).max(11), z.string()]),
    values: z.record(z.string(), z.union([z.number(), z.boolean(), z.string()])),
    rescatter: z.boolean().optional(),
  },
  "terrain_scatter_set",
  {
    annotations: edit_tool,
    map_args: (args) => {
      const entries = Object.entries(args.values ?? {});
      if (entries.length === 0)
      {
        throw new Error("values must set at least one attribute");
      }
      const mapped = {
        layer: args.layer,
        count: entries.length,
      };
      if (args.id !== undefined)
      {
        mapped.id = args.id;
      }
      if (args.rescatter !== undefined)
      {
        mapped.rescatter = args.rescatter;
      }
      entries.forEach(([name, value], i) =>
      {
        mapped[`attribute_${i}`] = name;
        mapped[`value_${i}`] = value;
      });
      return mapped;
    },
  },
);

register_tool(
  server,
  "terrain_layers_get",
  "Read the terrain surface layers (up to 8 slots: meadow, rock, sand, dirt, gravel, snow, forest_floor, moss) with every rule attribute exactly as the world file stores it in <terrain><layers><layer>: slope and height bands, analysis influences, tiling_scale, blend_contrast, parallax (relief in metres, 0 skips the march), normal_strength, clearing, plus layer_quality, snow_amount, wetness, blend_height and the active debug_view. id is optional when the world has one terrain.",
  {
    id: z.string().optional(),
  },
  "terrain_layers_get",
  { annotations: read_only },
);

register_tool(
  server,
  "terrain_layers_set",
  "Edit one terrain surface layer and/or the terrain wide surface settings. layer is the slot index or layer name, values maps attribute names from terrain_layers_get to new values (e.g. {parallax: 0.05, normal_strength: 1.3, height_min: 3}). The surface reacts the same frame, scattered props keep their placement until the next scatter. debug_view (off, weights, dominant_layer, curvature, flow, occlusion, insolation, deposition, wear, talus, wetness) works outside edit mode and is never saved. world_save persists the rules.",
  {
    id: z.string().optional(),
    layer: z.union([z.number().int().min(0).max(7), z.string()]).optional(),
    values: z.record(z.string(), z.union([z.number(), z.boolean(), z.string()])).optional(),
    layer_quality: z.number().int().min(1).max(4).optional(),
    snow_amount: z.number().min(0).max(4).optional(),
    wetness: z.number().min(0).max(1).optional(),
    blend_height: z.number().min(0).max(10).optional(),
    debug_view: z.string().optional(),
  },
  "terrain_layers_set",
  {
    annotations: edit_tool,
    map_args: (args) => {
      const { layer, values, ...mapped } = args;
      const entries = Object.entries(values ?? {});
      if ((layer === undefined) !== (entries.length === 0))
      {
        throw new Error("layer and values go together, values must set at least one attribute");
      }
      if (layer !== undefined)
      {
        mapped.layer = layer;
        mapped.count = entries.length;
        entries.forEach(([name, value], i) =>
        {
          mapped[`attribute_${i}`] = name;
          mapped[`value_${i}`] = value;
        });
      }
      return mapped;
    },
  },
);

register_tool(
  server,
  "terrain_surface_sample",
  "Sample the terrain at world space points: height, the dominant surface layer the cpu mirror of the shader picks, and the baked analysis channels (curvature, flow, occlusion, insolation, deposition, wear, talus, woodland, prop masks). points is a flat x,z list, up to 256 points. Shader only effects such as grass clearings are not part of the cpu mirror.",
  {
    id: z.string().optional(),
    points: z.array(z.number()).min(2).max(512),
  },
  "terrain_surface_sample",
  {
    annotations: read_only,
    map_args: (args) => ({ ...args, points: args.points.join(",") }),
  },
);

register_tool(
  server,
  "console_read",
  "Read recent Spartan console/log output, optionally filtered by minimum severity.",
  {
    limit: z.number().int().min(1).max(500).optional(),
    minimum_type: z.enum(["info", "warning", "error"]).optional(),
  },
  "console_read",
  { annotations: read_only, outputSchema: output_schemas.console_read },
);

register_tool(server, "world_summary", "Read the current world name, path, counts, environment, and bounds.", {}, "world_summary", {
  annotations: read_only,
  outputSchema: output_schemas.world_summary,
});

register_tool(
  server,
  "world_resource_directory_get",
  "Read the active world resource directory and shared MCP library paths.",
  {},
  "world_resource_directory_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.generic,
  },
);

register_tool(server, "context_snapshot", "Read engine status, world summary, and current selection in one native request.", {}, "context_snapshot", {
  annotations: read_only,
  outputSchema: output_schemas.context_snapshot,
});

const world_asset_identity_schema = {
  asset_id: z.string().optional(),
  id: z.string().optional(),
};
const world_asset_register_schema = {
  type: z.enum(["mesh", "material", "prefab", "texture"]),
  name: z.string().min(1),
  asset_id: z.string().optional(),
  path: z.string(),
  thumbnail_path: z.string().nullable().optional(),
  aliases: z.array(z.string()).optional(),
  tags: z.array(z.string()).optional(),
  constraints: z.record(z.string(), z.any()).optional(),
  source: z.any().optional(),
  quality_score: z.number().min(0).max(100).optional(),
  verified: z.boolean().optional(),
  checks: z.record(z.string(), z.boolean()).optional(),
  required_checks: z.array(z.string()).optional(),
  notes: z.string().optional(),
};

register_local_tool(
  "world_asset_search",
  {
    description: "Search the shared project asset catalog by semantic name, aliases, tags, type, dimensions, style, and material constraints.",
    inputSchema: {
      query: z.string().optional(),
      type: z.enum(["mesh", "material", "prefab", "texture"]).optional(),
      tags: z.array(z.string()).optional(),
      style: z.array(z.string()).optional(),
      materials: z.array(z.string()).optional(),
      dimensions: z.record(z.string(), z.any()).optional(),
      limit: z.number().int().min(1).max(100).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_asset_search(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "world_asset_inspect",
  {
    description: "Inspect one reusable world asset and its current metadata, paths, dependencies, and quality.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_asset_inspect(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "world_asset_register",
  {
    description: "Atomically create or replace a reusable world asset and its semantic metadata at stable shared project paths.",
    inputSchema: world_asset_register_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_register(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "world_asset_fork",
  {
    description: "Fork the current asset into an editable source draft without changing the cataloged asset.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_fork(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "world_asset_load",
  {
    description: "Load the current cataloged asset into the engine, instantiating prefabs when applicable.",
    inputSchema: {
      ...world_asset_identity_schema,
      parent_id: z.string().optional(),
      name: z.string().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_load(
      project_root,
      await acquire_resource_directory(),
      args,
      send_engine_command,
    ),
  ),
);

register_local_tool(
  "asset_viewer_revision_status",
  {
    description:
      "Read the persistent revision candidate for one registered asset without changing either copy.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_asset_candidate_status(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "asset_viewer_revision_preview",
  {
    description:
      "Load and preview a persistent revision candidate without changing the registered asset.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    (async () =>
    {
      const status = await world_asset_candidate_status(
        project_root,
        await acquire_resource_directory(),
        args,
      );
      if (!status.ok || !status.candidate_active)
      {
        return {
          ...status,
          ok: false,
          error:
            status.error ??
            "asset has no pending revision candidate",
        };
      }
      const asset_id = status.base_asset_id;
      const type =
        status.candidate?.candidate_catalog_asset?.type;
      if (
        type === "material" ||
        type === "texture"
      )
      {
        const preview = await send_engine_command(
          "asset_viewer_preview_path",
          { path: status.candidate_path },
        );
        return {
          ...status,
          ok: preview.ok,
          preview,
        };
      }
      const created = await send_engine_command(
        "entity_create_empty",
        {
          name: `${asset_id}_candidate_preview`,
          active: false,
          transient: true,
          tags: ["revision_candidate_preview"],
        },
      );
      if (!created.ok)
      {
        return created;
      }
      const loaded = type === "mesh"
        ? await send_engine_command(
            "render_set_mesh",
            {
              id: created.entity.id,
              mesh: status.candidate_path,
            },
          )
        : await send_engine_command(
            "prefab_load",
            {
              path: status.candidate_path,
              parent_id: created.entity.id,
              name: `${asset_id}_candidate_preview`,
            },
          );
      if (!loaded.ok)
      {
        return loaded;
      }
      const preview = await send_engine_command(
        "asset_viewer_preview_entity",
        { id: created.entity.id },
      );
      return {
        ...status,
        ok: preview.ok,
        preview,
        preview_entity_id: created.entity.id,
      };
    })(),
  ),
);

register_local_tool(
  "asset_viewer_revision_apply",
  {
    description:
      "Atomically replace a registered asset with its reviewed candidate. Requires the current generation and explicit confirmation.",
    inputSchema: {
      ...world_asset_identity_schema,
      generation: z.number().int().min(1),
      confirm: z.literal(true),
    },
    outputSchema: output_schemas.generic,
    annotations: destructive_tool,
  },
  async (args) => catalog_tool_result(
    (async () =>
    {
      const result = await world_asset_candidate_apply(
        project_root,
        await acquire_resource_directory(),
        args,
      );
      if (result.ok)
      {
        await send_engine_command(
          "asset_viewer_refresh",
          {},
        );
        result.asset_viewer = await send_engine_command(
          "asset_viewer_select",
          { asset_id: result.asset.id },
        );
      }
      return result;
    })(),
  ),
);

register_local_tool(
  "asset_viewer_revision_discard",
  {
    description:
      "Delete only a pending revision candidate and keep the registered asset unchanged. Requires the current generation and explicit confirmation.",
    inputSchema: {
      ...world_asset_identity_schema,
      generation: z.number().int().min(1),
      confirm: z.literal(true),
    },
    outputSchema: output_schemas.generic,
    annotations: destructive_tool,
  },
  async (args) => catalog_tool_result(
    world_asset_candidate_discard(
      project_root,
      await acquire_resource_directory(),
      args,
    ),
  ),
);

register_local_tool(
  "world_material_inspect",
  {
    description: "Inspect a cataloged material and its live native material properties and texture slots.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async (args) => catalog_tool_result(
    world_material_inspect(
      project_root,
      await acquire_resource_directory(),
      args,
      send_engine_command,
    ),
  ),
);

register_local_tool(
  "world_material_fork",
  {
    description: "Fork a cataloged material into editable source JSON without mutating its current XML.",
    inputSchema: world_asset_identity_schema,
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_material_fork(
      project_root,
      await acquire_resource_directory(),
      args,
      send_engine_command,
    ),
  ),
);

register_local_tool(
  "world_material_publish",
  {
    description: "Publish editable material source JSON through native material commands and replace the current catalog asset.",
    inputSchema: {
      ...world_asset_identity_schema,
      source: z.record(z.string(), z.any()).optional(),
      draft_path: z.string().optional(),
      properties: z.record(z.string(), z.number()).optional(),
      textures: z.record(z.string(), z.any()).optional(),
      quality_score: z.number().min(0).max(100).optional(),
      verified: z.boolean().optional(),
      checks: z.record(z.string(), z.boolean()).optional(),
      required_checks: z.array(z.string()).optional(),
      notes: z.string().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => catalog_tool_result(
    world_material_publish(
      project_root,
      await acquire_resource_directory(),
      args,
      send_engine_command,
    ),
  ),
);

register_tool(server, "camera_snapshot", "Read the live editor camera position and basis vectors for camera-relative placement.", {}, "camera_snapshot", {
  annotations: read_only,
  outputSchema: output_schemas.camera_snapshot,
});

register_tool(
  server,
  "camera_set_view",
  "Set the camera position and rotation in edit or paused play mode, or look at a target point. In play mode (running or paused) with the first person player camera this teleports the player: position is the eye position and the controller capsule moves with it. Exit an occupied car first to release its chase camera. look_at is an alias for target.",
  {
    position: vector3.optional(),
    rotation_euler: vector3.optional(),
    target: vector3.optional(),
    look_at: vector3.optional(),
  },
  "camera_set_view",
  { annotations: edit_tool, outputSchema: output_schemas.camera_snapshot },
);

register_tool(
  server,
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

// sequencer time arguments: seconds, or beat:N / bar:N (1 based, from the bpm grid) / marker:NAME, each with an optional +/-seconds
const sequencer_time = z.union([z.number().min(0), z.string().min(1)]);

register_tool(server, "sequencer_get", "Read the sequencer state: duration, loop, playback time, preview flag, the sorted camera shots (with rig and move fields when animated), the spline_events track, the drive_events track (each with its speed keys and a live autopilot readout: staged, active, distance, speed_kmh, target_kmh, lateral_error, throttle, brake, steering), the current world time_scale, the cinematic block (curves per channel, titles, markers, music, bpm grid, fade colour) and the render status (active, frames_written, frames_total, directory, last_error, files, times).", {}, "sequencer_get", {
  annotations: read_only,
});

register_tool(
  server,
  "sequencer_set",
  "Set sequencer duration in seconds, loop flag, playhead time, widget visibility, or preview. preview true keeps the shot under the playhead driving the render camera while paused, so camera shots can be framed with sequencer_set time + screenshot_take. file opens another sequence first (a name like plan or plan.xml from timelines/, or a path), the same as picking it in the toolbar list or dropping it on the sequencer; the reply lists file and every sequence in the project. A world load returns to the world's own timelines/<world>.xml. Only the arguments you pass change.",
  {
    file: z.string().optional(),
    duration: z.number().min(1).max(3600).optional(),
    loop: z.boolean().optional(),
    time: sequencer_time.optional(),
    visible: z.boolean().optional(),
    preview: z.boolean().optional(),
  },
  "sequencer_set",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_drive",
  "Manually record an occupied car and nearby actors during play. Stop keeps the take in memory. Review pauses the live world. Use sequencer_playback to scrub or play, trim to set source offset and speed, or live to return. Save and load local drives by name.",
  {
    action: z.enum(["status", "record", "stop", "review", "trim", "live", "save", "load"]),
    name: z.string().regex(/^[A-Za-z0-9_-]{1,64}$/).optional(),
    offset: z.number().nonnegative().optional(),
    rate: z.number().min(0.05).max(4).optional(),
  },
  "sequencer_drive",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_race",
  "Arm before a four-car road race. arm_ai drives the occupied player car at green. replay freezes live physics and binds the take to the same car model on a live grid. Use sequencer_playback or sequencer_render with no drive events. live exits review or cancels recording. cars lists current camera target IDs, player first.",
  {
    action: z.enum(["status", "arm_ai", "arm", "replay", "trim", "live", "save", "load"]),
    name: z.string().regex(/^[A-Za-z0-9_-]{1,64}$/).optional().describe("local take name for save or load"),
    offset: z.number().nonnegative().optional().describe("source seconds at timeline zero for replay or trim"),
    rate: z.number().min(0.05).max(4).optional().describe("source seconds per timeline second"),
  },
  "sequencer_race",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_playback",
  "Control sequencer playback. While playing, the event under the playhead drives the render camera. Play stages every drive event car at its start pose once the play boot is done, entering (and unpausing) play mode itself when the sequence has drive events; stop rewinds, hands the cars back and leaves play mode again if play entered it.",
  {
    action: z.enum(["play", "pause", "stop"]),
    time: sequencer_time.optional().describe("play or pause: move the playhead here first. Camera events follow it; drive event cars are simulated, so they still start from their staged pose"),
  },
  "sequencer_playback",
  { annotations: edit_tool },
);

const sequencer_shot_schema = {
  camera: z.union([z.string(), z.number().int()]).optional().describe("camera entity id or name, omit for animated shots to use the shared sequencer_camera (created on demand, copies the live camera's lens and exposure)"),
  target: z.union([z.string(), z.number().int()]).optional().describe("entity to look at; with a target the look points are offsets in the target's local space. 'none' clears"),
  rig: z.boolean().optional().describe("animated shot, turned on automatically by any motion argument"),
  space: z.enum(["world", "anchor", "heading"]).optional().describe("world: fixed world positions. anchor: rigidly mounted on the anchor, rolls and pitches with it (bumper, wheel, hood cams). heading: follows the anchor's position and yaw but stays level (camera car, tracking and orbit shots)"),
  anchor: z.union([z.string(), z.number().int()]).optional().describe("entity the shot space follows, a car prefab resolves to its physics root and its space starts on the ground under the car, so y is height above the road (~0.55 frames the middle of a sports car). In anchor space +z is forward, +x right, +y up"),
  position_start: vector3.optional().describe("camera position at the shot start, in the shot space"),
  position_end: vector3.optional().describe("camera position at the shot end, in the shot space"),
  position: vector3.optional().describe("sets start and end together, a locked-off camera"),
  look_start: vector3.optional().describe("point looked at at the shot start, in the shot space (or offset from target)"),
  look_end: vector3.optional(),
  look: vector3.optional().describe("sets look start and end together"),
  fov: z.number().min(1).max(150).optional().describe("horizontal fov degrees for the whole shot, ~20 telephoto, ~40 normal, ~75 wide"),
  fov_start: z.number().min(0).max(150).optional(),
  fov_end: z.number().min(0).max(150).optional().describe("animate to this fov, a zoom"),
  aperture: z.number().min(0).max(32).optional().describe("f-stop, low values (1.4-2.8) give shallow depth of field with auto focus on the screen centre"),
  portrait_light: z.number().min(0).max(100000).optional().describe("portrait key light in lux at the face, with a cooler rim. Zero uses only scene lighting"),
  exposure_bias: z.number().min(-10).max(10).optional().describe("shot compensation in stops relative to the camera's automatic exposure"),
  roll: z.number().min(-45).max(45).optional().describe("dutch angle degrees"),
  shake: z.number().min(0).max(3).optional().describe("handheld sway 0-1, anchor space also adds engine vibration"),
  lag: z.number().min(0).max(2).optional().describe("heading space only, seconds the camera heading trails the car so it swings out into corners"),
  ease: z.enum(["linear", "in_out", "in", "out"]).optional().describe("motion curve from start to end over the shot, default in_out"),
  move: z.enum(["rig", "orbit", "dolly_zoom", "path", "portrait"]).optional().describe([
    "portrait: position and look offsets from the animated player's eyes, +Z in front of the face. Defaults to a 1 m distance and 26 degree horizontal FOV. Focus follows the eyes when depth of field is enabled.",
    "camera move. rig: position/look start to end. orbit: circles the target (or look point) from orbit_angle_start to orbit_angle_end degrees at orbit_radius/orbit_height, pair with a sequencer_time span at 0 for a frozen-time Matrix shot.",
    "dolly_zoom: moves position_start to position_end while the fov compensates so the subject keeps its size (vertigo). path: flies along a spline (path) from path_start to path_end (0-1), offset by position_start/end in the path frame, looking at target or ahead",
  ].join(" ")),
  orbit_radius: z.number().min(0.1).max(500).optional(),
  orbit_height: z.number().min(-100).max(500).optional().describe("meters above the orbit centre"),
  orbit_angle_start: z.number().min(-3600).max(3600).optional().describe("degrees around the centre measured from the target's (or anchor's) forward: 0 faces its nose, 90 its side, 180 its tail"),
  orbit_angle_end: z.number().min(-3600).max(3600).optional(),
  orbit_rise: z.number().min(-100).max(100).optional().describe("meters the camera climbs over the shot"),
  path: z.union([z.string(), z.number().int()]).optional().describe("spline entity for move path, setting it implies move path"),
  path_start: z.number().min(0).max(1).optional(),
  path_end: z.number().min(0).max(1).optional(),
  blend_in: z.number().min(0).max(10).optional().describe("seconds the shot blends in from the previous shot's pose instead of cutting, ~0.3 whip pan, 1-2 smooth transition"),
};

register_tool(
  server,
  "sequencer_event_add",
  [
    "Add a camera shot at a time in seconds; it stays live until the next shot.",
    "A plain cut takes camera (+ optional target lock). An animated shot moves the camera from position_start to position_end and look_start to look_end over its duration in a chosen space",
    "(world, anchor rigidly mounted on a car, heading = level camera car following a car), with fov zoom, aperture, roll, handheld shake and ease.",
    "Camera poses are applied after physics and before rendering, so car mounted shots never lag. Consecutive shots cut hard: temporal history is reset.",
  ].join(" "),
  {
    time: sequencer_time,
    ...sequencer_shot_schema,
  },
  "sequencer_event_add",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_event_update",
  "Change any field of an existing shot by index (time, camera, target, or any rig field). Pass target 'none' to clear the lock, rig false to turn animation off. Events are re-sorted by time, so re-read indices from the returned state.",
  {
    index: z.number().int().min(0),
    time: sequencer_time.optional(),
    ...sequencer_shot_schema,
  },
  "sequencer_event_update",
  { annotations: edit_tool },
);

const sequencer_drive_schema = {
  car: z.union([z.string(), z.number().int()]).optional().describe("any entity of a drivable car, defaults to the first drivable car"),
  spline: z.union([z.string(), z.number().int()]).optional().describe("road spline entity id or name the car follows"),
  start_distance: z.number().min(0).optional().describe("meters along the (possibly reversed) spline where the car is staged at rest"),
  lane_offset: z.number().optional().describe("meters right of the spline centerline"),
  max_lateral_g: z.number().min(0.1).max(2).optional().describe("corner speed limit, the autopilot brakes ahead of corners to respect it, ~0.7 wet, ~1.0 dry"),
  reverse: z.boolean().optional().describe("drive from the spline end toward its start"),
  speed_keys: z.array(z.number()).optional().describe("flat pairs of absolute timeline seconds and target km/h, e.g. [2,0,6,160,9,70]; linear between keys, held past the ends"),
  rev_keys: z.array(z.number()).optional().describe("flat pairs of absolute timeline seconds and throttle 0-1, e.g. [7,0,7.4,1,8,0.2]; between the first and last key, wherever the speed keys hold the car at 0 and it has stopped, it sits in neutral on the handbrake and revs on the spot, so one event can rev, drive, park and rev again"),
  burnouts: z.array(z.number()).optional().describe("flat triples of start seconds, end seconds and throttle 0.82-1, e.g. [4,7,1]; while the speed keys hold the car at 0 it does a line lock burnout in first gear (fronts braked, rears spinning, tire smoke) and launches when the span ends and the speed keys rise; wins over rev_keys, [] clears"),
};

register_tool(
  server,
  "sequencer_drive_add",
  [
    "Add a drive event on the third track: during [start, end] a drivable car is driven along a road spline by an autopilot through the real vehicle simulation",
    "(pure pursuit steering, speed keys, corner speed limiting), so the body pitches, rolls and the rain on it reacts to real accelerations.",
    "Only works in play mode: sequencer_playback play (or sequencer_render start) stages the car at rest at start_distance, holds it on the handbrake until start, and after end brakes it to a stop.",
    "Several drive events on the same car are takes: the earliest stages at play start, each later one teleports the car to its own spline when its start comes, rolling at its first keyed speed (a hard cut to another location, cut the camera at the same time).",
  ].join(" "),
  {
    start: sequencer_time,
    end: sequencer_time,
    ...sequencer_drive_schema,
  },
  "sequencer_drive_add",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_drive_update",
  "Change any field of an existing drive event by index. speed_keys and rev_keys replace the whole profile.",
  {
    index: z.number().int().min(0),
    start: sequencer_time.optional(),
    end: sequencer_time.optional(),
    ...sequencer_drive_schema,
  },
  "sequencer_drive_update",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_drive_remove",
  "Remove one drive event by index, or pass all=true to clear every drive event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_drive_remove",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_render",
  [
    "Render the sequence to a png frame sequence (frame_00000.png ...) at a fixed timestep: every frame advances simulation, physics and rain by exactly 1/fps however long it takes to draw,",
    "text and editor overlays are left out, and the playback restarts from a preroll before time 0 so staged cars settle. Drive events need play mode (unpaused).",
    "action start returns immediately, poll with action status or sequencer_get until render.active is false. directory is relative to the project root. stride keeps every nth frame for quick previews; start/end capture a sub range but always simulate from 0.",
  ].join(" "),
  {
    action: z.enum(["start", "stop", "status"]),
    fps: z.number().min(1).max(120).optional(),
    start: sequencer_time.optional(),
    end: sequencer_time.optional(),
    preroll: z.number().min(0).max(30).optional(),
    stride: z.number().int().min(1).optional(),
    directory: z.string().optional(),
  },
  "sequencer_render",
  { annotations: edit_tool },
);

const sequencer_ease = z.enum(["linear", "in_out", "in", "out", "hold"]);
const sequencer_curve_schema = {
  time: sequencer_time.optional().describe("set: key time. remove: removes the key within 0.05 s"),
  value: z.number().optional(),
  ease: sequencer_ease.optional().describe("shape of the segment arriving at the key, hold steps (a cut), default in_out"),
  keys: z.array(z.union([
    z.object({ time: sequencer_time, value: z.number(), ease: sequencer_ease.optional() }),
    z.array(z.union([z.number(), z.string()])).min(2).max(3),
  ])).optional().describe("several keys at once, [{time, value, ease}] or [[time, value, ease?]]"),
  replace: z.boolean().optional().describe("with keys, clear the channel first"),
  start: sequencer_time.optional().describe("span start"),
  end: sequencer_time.optional().describe("span end"),
  ramp: z.number().min(0).max(10).optional().describe("span: seconds to ramp in and out, 0 cuts, default 0.25"),
  base: z.number().optional().describe("span: value outside the span, defaults to the current curve value"),
  index: z.number().int().min(0).optional().describe("remove: key index"),
  all: z.boolean().optional().describe("clear: every channel of the group"),
};
const sequencer_curve_text = [
  "Curves are eased keys on the sequencer timeline, held flat before the first and after the last key; channels without keys leave the engine alone and everything is restored when playback stops.",
  "action set (time + value, or keys), span (value between start and end with ramps, replacing keys inside: the fastest way to make a moment), remove (index or time), clear (channel, or all), list.",
  "Omitting action means set when value or keys are given, else list. Times accept seconds, beat:N, bar:N or marker:NAME with an optional +/-seconds.",
].join(" ");

register_tool(
  server,
  "sequencer_time",
  [
    "Slow motion and frozen time on the sequencer timeline: the time_scale channel scales the world clock (physics, cars, particles, rain, ocean, animation) while the timeline and the camera keep running in real time.",
    "0 freezes the world, so a span at 0 under an orbit shot is a Matrix style bullet time sweep; 0.25 is classic slow motion; >1 speeds up.",
    "World audio is pitched down and muffled with the slow down unless sequencer_audio slowmo_audio is off, music stays clean. Drive speed keys are timeline seconds, so a car covers less road during slow motion.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list"]).optional(),
    channel: z.enum(["time_scale"]).optional(),
    ...sequencer_curve_schema,
  },
  "sequencer_time",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_world",
  [
    "Animate the environment over the sequence: time_of_day (local solar hours, values past 24 run into the next day, so 17.5 to 20.5 is a sunset), rain, clouds and puddles (0-1) and wind (m/s).",
    "While time_of_day is keyed the environment clock is pinned so only the keys move the sun. World channels have no neutral value: a span needs base when the channel has no keys yet.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list"]).optional(),
    channel: z.enum(["time_of_day", "rain", "clouds", "wind", "puddles"]).optional(),
    ...sequencer_curve_schema,
  },
  "sequencer_world",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_audio",
  [
    "Mix the showcase audio over time. Curves: gain_vehicle (engine, tyres, wind on the car), gain_ambience (rain, wind, ocean), gain_sfx (everything else), gain_music, each 0-4 with 1 neutral, and muffle 0-1 (a low pass on the world groups, the underwater or dream feel).",
    "group can stand in for channel (vehicle, ambience, sfx, music). Typical cut: span gain_vehicle down and gain_music up under a montage, then swap back for an engine moment.",
    "action music sets the music clip (path relative to the project root or absolute, start = timeline second the song starts, offset = seconds into the song, volume); it plays in sync with the playhead during live playback only, not in sequencer_render or capture stills.",
    "action slowmo_audio (enabled) toggles the pitch and muffle that follow time_scale. action meter returns each group's peak (and dB) since the previous meter call plus its gain, muffle and pitch, call it twice during playback to check the mix.",
    "action group (entity + group) assigns every audio source under an entity to a mixer group when auto detection got it wrong.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list", "music", "slowmo_audio", "meter", "group"]).optional(),
    channel: z.enum(["gain_vehicle", "gain_ambience", "gain_sfx", "gain_music", "muffle"]).optional(),
    group: z.string().optional().describe("curve actions: vehicle, ambience, sfx or music as a channel shortcut. action group: auto, vehicle, ambience, sfx or music"),
    entity: z.union([z.string(), z.number().int()]).optional().describe("action group: entity whose audio sources are reassigned"),
    path: z.string().optional().describe("action music: audio file, empty string removes the music"),
    offset: z.number().min(0).optional().describe("action music: seconds into the song at its start time"),
    volume: z.number().min(0).max(4).optional(),
    enabled: z.boolean().optional().describe("action slowmo_audio"),
    ...sequencer_curve_schema,
  },
  "sequencer_audio",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_overlay",
  [
    "Transitions and titles drawn over the final image, kept in clean captures and renders. Curves: fade (0 clear to 1 solid fade_color) and letterbox (target aspect such as 2.39 or 2.0, below 1 is off; animating from 0 slides the bars in from the screen aspect).",
    "action fade_in / fade_out (time, duration) writes the two fade keys for you, fade_color (color r,g,b 0-1) sets the fade colour (black by default, white for a flash).",
    "action title (text, start, end or duration, position center / lower_third / top or x,y as screen fractions, large, fade seconds, color, style plain / trailer / legend, kicker, accent) adds a title card. style trailer: centered tracked capitals that slowly track out, kicker above in the accent colour, a hairline rule and the text's later lines as a tagline below. style legend: a left aligned caption card at x,y (its top left), tracked kicker, the first text line as headline and later lines as body, sliding in from the left, title_update (index + fields), title_remove (index or all).",
    "Use \\n in text for a second line.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list", "fade_in", "fade_out", "fade_color", "title", "title_update", "title_remove"]).optional(),
    channel: z.enum(["fade", "letterbox"]).optional(),
    text: z.string().optional(),
    duration: z.number().min(0).max(600).optional().describe("title length, or fade_in/fade_out length (default 1)"),
    position: z.enum(["center", "lower_third", "top"]).optional(),
    x: z.number().min(0).max(1).optional(),
    y: z.number().min(0).max(1).optional(),
    large: z.boolean().optional().describe("title font size, default true"),
    fade: z.number().min(0).max(10).optional().describe("title fade in and out seconds, default 0.5"),
    color: vector3.optional().describe("title colour or fade_color, rgb 0-1"),
    style: z.enum(["plain", "trailer", "legend"]).optional().describe("title layout and animation, default plain"),
    kicker: z.string().optional().describe("small tracked line above the title in the accent colour, trailer and legend styles"),
    accent: vector3.optional().describe("trailer and legend accent colour (kicker, trailer rule), rgb 0-1"),
    ...sequencer_curve_schema,
  },
  "sequencer_overlay",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_markers",
  [
    "Beat sync and named moments. action grid sets bpm, beat_offset (seconds of the first downbeat), beats_per_bar and snap (panel dragging snaps to beats, hold Alt to disable).",
    "With a grid every time argument of the sequencer tools accepts beat:N and bar:N (1 based), e.g. cut on bar:5 and slow down from beat:17-0.1.",
    "action set (name, time) adds or moves a named marker, usable as marker:NAME; remove (index, name or all); resolve (times) turns references into seconds; list returns the state.",
    "action analyze listens to the music (path, or the clip set with sequencer_audio music): bpm, confidence, first_downbeat, bar_energy and sections (intro, build, drop, breakdown, outro) in song seconds plus timeline seconds.",
    "With apply (default true) it makes the file the music clip, fits the beat grid at the clip's start and offset and marks each section start on the timeline (marker:drop, marker:build_2...).",
    "To begin the music at a section, set the sequencer_audio music offset to that section's start and analyze again.",
  ].join(" "),
  {
    action: z.enum(["list", "set", "remove", "grid", "resolve", "analyze"]).optional(),
    path: z.string().optional().describe("analyze: mp3 or wav, absolute or relative to the project root, defaults to the music clip"),
    apply: z.boolean().optional().describe("analyze: set the grid and section markers, default true"),
    name: z.string().optional(),
    time: sequencer_time.optional(),
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
    bpm: z.number().min(0).max(400).optional().describe("0 turns the grid off"),
    beat_offset: z.number().optional(),
    beats_per_bar: z.number().int().min(1).max(16).optional(),
    snap: z.boolean().optional(),
    times: z.array(sequencer_time).optional(),
  },
  "sequencer_markers",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_sample",
  "Read what the sequence does at given times without moving the playhead: the active shot (index, move, target), beat and bar, time_scale plus every keyed track value, visible titles and a marker when one sits within 0.05 s. Cheap, use it to check a cut before capturing stills with sequencer_capture.",
  {
    times: z.array(sequencer_time).min(1).max(256),
  },
  "sequencer_sample",
  { annotations: read_only },
);

register_tool(
  server,
  "spline_query",
  [
    "Read everything needed for spline math in one call: arc length in meters, closed loop flag, world space control points, and every spline_follower entity driving along it with speed, follow mode, progress and travel_time_seconds (length / speed).",
    "Omit id to auto-pick the spline that has followers. By default every camera in the world is projected onto the spline; pass closest_to as a comma separated list of entity ids or names to project specific entities instead.",
    "Each closest entry has arc_distance from the start and pass_time_seconds (arc_distance / follower speed), which are the exact sequencer camera cut moments, no sampling needed on your side.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    closest_to: z.string().optional(),
  },
  "spline_query",
  { annotations: read_only },
);

register_tool(
  server,
  "spline_distribute",
  [
    "Spread entities evenly along a spline by arc length in one call, no math needed on your side.",
    "Omit id to auto-pick the first spline entity. Omit entities to distribute every camera child of the spline entity; or pass entities as a comma separated list of ids or names.",
    "Entities keep their order along the road and their lateral offset and framing relative to it, so cameras stay aimed sensibly. Returns each entity with its new arc_distance and position.",
    "To move entities off the road use edge_offset: signed meters beyond the road edge (positive = right of travel, negative = left), tracking the road width at each point, so edge_offset 2 always clears the asphalt even when the width varies.",
    "Optional lateral_offset is signed meters from the road centerline instead (ignores road width); optional height places entities that many meters above the road surface.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    entities: z.string().optional(),
    edge_offset: z.number().optional(),
    lateral_offset: z.number().optional(),
    height: z.number().optional(),
  },
  "spline_distribute",
  { annotations: edit_tool },
);

register_tool(
  server,
  "world_landmarks",
  [
    "Scan the world for city-scale landmarks in one call: root entities plus any entity tagged landmark.",
    "Returns id, name, position, child_count, optional subtree bounding_box, and filters out ground/camera/sun noise.",
    "Use this before city development prompts such as connecting gas_station, dockyard, and airway with roads.",
  ].join(" "),
  {
    limit: z.number().int().min(1).max(1000).optional(),
    include_tagged: z.boolean().optional(),
  },
  "world_landmarks",
  { annotations: read_only },
);

register_tool(
  server,
  "spline_create_road",
  [
    "Create a driveable spline road in one call from world-space control points.",
    "points is a flat xyz list with at least two points, e.g. x0,y0,z0,x1,y1,z1. Defaults: profile road, conform_to_terrain true, mesh_enabled true.",
    "The road does not copy the terrain slope, it is regraded so no stretch exceeds max_grade_degrees (default 15), ramping up before hills and cutting through crests by up to max_cut.",
    "Carve the terrain to support the finished deck with cut and fill slopes. Moving or deleting the road restores the ground automatically.",
    "Prefer this over hand-building spline_point_* children. Returns entity receipt, point_count, and length.",
  ].join(" "),
  {
    points: z.string().describe("flat comma separated world xyz list, at least two points"),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    sidewalk_enabled: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    mesh_enabled: z.boolean().optional(),
    grade_limit_enabled: z.boolean().optional().describe("default true, regrade the road to a drivable slope"),
    max_grade_degrees: z.number().optional().describe("steepest allowed longitudinal slope, default 8"),
    max_cut: z.number().optional().describe("meters the road may sink into a hill before it ramps instead, default 20"),
    grade_smoothing: z.number().optional().describe("0 to 1, how much of the smoothed profile to take, default 0.9"),
    smoothing_length: z.number().optional().describe("meters of arc the elevation is averaged over, raise to iron out rolling terrain, default 160"),
    embankment_enabled: z.boolean().optional().describe("default true, sloped banks fill the gap under a raised deck"),
    embankment_slope_degrees: z.number().optional().describe("fill slope angle, default 50"),
    embankment_max_height: z.number().optional().describe("above this the deck reads as a viaduct, default 8"),
    carve_terrain: z.boolean().optional().describe("grade the ground to meet the road. Defaults to true for terrain-following roads and false for fixed heights. Leave off for bridges."),
    carve_bed_drop: z.number().optional().describe("how far the graded bed sits below the road surface, default 0.15"),
    carve_fill_slope_degrees: z.number().optional().describe("embankment face angle, default 33"),
    carve_cut_slope_degrees: z.number().optional().describe("cut face angle, default 45"),
    carve_max_shoulder: z.number().optional().describe("how far cut and fill faces may reach from the road, default 60"),
  },
  "spline_create_road",
  { annotations: edit_tool },
);

register_tool(
  server,
  "spline_set_control_points",
  [
    "Replace or append world-space control points on an existing spline, then regenerate the road mesh when mesh_enabled.",
    "points is a flat xyz list. append false replaces all spline_point_* children; append true adds more points.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]),
    points: z.string().describe("flat comma separated world xyz list"),
    append: z.boolean().optional(),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    mesh_enabled: z.boolean().optional(),
  },
  "spline_set_control_points",
  { annotations: edit_tool },
);

register_tool(
  server,
  "spline_reroute",
  [
    "Reroute an existing spline road around buildings, districts, and other roads without deleting its lights/cameras/props.",
    "Captures child lateral offsets, skirts obstacles with clearance, regenerates the mesh, then redistributes cameras/lights/road props along the new path.",
    "Also reclaims stranded road_light_* / road_prop_* furniture left behind by earlier edits and reparents it under the road.",
    "Pass id or name (defaults to spline_road). Optional from/to landmark names snap ends to district edges. Optional via adds midpoints.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    name: z.string().optional().describe("spline entity name, e.g. spline_road"),
    from: z.string().optional().describe("start landmark name or id"),
    to: z.string().optional().describe("end landmark name or id"),
    via: z.string().optional().describe("optional flat xyz midpoints"),
    clearance: z.number().optional().describe("meters of padding around obstacles, default 14"),
    keep_children: z.boolean().optional().describe("default true, redistribute lights/cameras/props"),
  },
  "spline_reroute",
  { annotations: edit_tool },
);

register_tool(
  server,
  "spline_connect",
  [
    "Connect ordered landmarks with one spline road. landmarks is a comma separated list of entity names or ids, at least two.",
    "Approaches district edges instead of centers, so roads do not drive through runways, yards, or building footprints.",
    "Skirts large root AABBs by default (avoid_obstacles true, clearance 12, standoff clearance+4). Optional via adds explicit midpoints for arterial routing.",
    "For a network, prefer one arterial with spur branches and junctions, not a complete triangle between every landmark.",
  ].join(" "),
  {
    landmarks: z.string().describe("comma separated entity names or ids, at least two"),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    via: z.string().optional().describe("optional flat xyz midpoints for planned arterial routing"),
    avoid_obstacles: z.boolean().optional().describe("default true, detour around large root entity bounds including destinations"),
    clearance: z.number().optional().describe("meters of padding around obstacles, default 12"),
    standoff: z.number().optional().describe("meters outside landmark bounds for approach points, default clearance+4"),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    sidewalk_enabled: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    mesh_enabled: z.boolean().optional(),
    grade_limit_enabled: z.boolean().optional().describe("default true, regrade the road to a drivable slope"),
    max_grade_degrees: z.number().optional().describe("steepest allowed longitudinal slope, default 8"),
    max_cut: z.number().optional().describe("meters the road may sink into a hill before it ramps instead, default 20"),
    grade_smoothing: z.number().optional().describe("0 to 1, how much of the smoothed profile to take, default 0.9"),
    smoothing_length: z.number().optional().describe("meters of arc the elevation is averaged over, raise to iron out rolling terrain, default 160"),
    embankment_enabled: z.boolean().optional().describe("default true, sloped banks fill the gap under a raised deck"),
    embankment_slope_degrees: z.number().optional().describe("fill slope angle, default 50"),
    embankment_max_height: z.number().optional().describe("above this the deck reads as a viaduct, default 8"),
    carve_terrain: z.boolean().optional().describe("grade the ground to meet the road. Defaults to true for terrain-following roads and false for fixed heights. Leave off for bridges."),
    carve_bed_drop: z.number().optional().describe("how far the graded bed sits below the road surface, default 0.15"),
    carve_fill_slope_degrees: z.number().optional().describe("embankment face angle, default 33"),
    carve_cut_slope_degrees: z.number().optional().describe("cut face angle, default 45"),
    carve_max_shoulder: z.number().optional().describe("how far cut and fill faces may reach from the road, default 60"),
  },
  "spline_connect",
  { annotations: edit_tool },
);

register_tool(
  server,
  "spline_junction",
  [
    "Snap two or more existing spline roads so their nearest endpoints share one junction point and regenerate meshes.",
    "roads is a comma separated list of road entity names or ids. Optional point is an explicit world xyz junction; otherwise the nearest endpoints are averaged.",
    "Use after spline_connect legs so a network meets cleanly at shared intersections.",
  ].join(" "),
  {
    roads: z.string().describe("comma separated spline road names or ids, at least two"),
    point: z.string().optional().describe("optional single world xyz junction point"),
  },
  "spline_junction",
  { annotations: edit_tool },
);

register_tool(
  server,
  "spline_decorate",
  [
    "Turn a bare spline road into a readable street: optional sidewalks, street-light poles with calibrated point lights, and roadside barrier props.",
    "Pass the road id. Defaults: sidewalks on, lights on, props on, spacing 28m, replace previous road_light_* / road_prop_* decoration.",
    "Call this after spline_connect / spline_junction. For richer custom decoration, still use entity_create_primitive_batch under a roadside parent.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]),
    spacing: z.number().optional().describe("meters between light poles, default 28"),
    lights: z.boolean().optional(),
    props: z.boolean().optional(),
    sidewalks: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    road_width: z.number().optional(),
    replace: z.boolean().optional(),
  },
  "spline_decorate",
  { annotations: edit_tool },
);

register_tool(
  server,
  "district_blockout",
  [
    "Block out one city district in a single call: root landmark parent, greybox massing, and calibrated lights.",
    "Presets: market, downtown (skyscrapers), park, industrial, residential, parking, plaza, gas_station.",
    "position is world xyz. footprint is width,depth meters. density is low, medium, or high. replace clears an existing same-named parent.",
    "Prefer this over hand-placing dozens of cubes. Use city_blockout to lay out many districts at once.",
  ].join(" "),
  {
    preset: z.enum(["market", "downtown", "skyscrapers", "park", "industrial", "residential", "parking", "plaza", "gas_station"]),
    name: z.string().optional(),
    position: z.string().optional().describe("world xyz, e.g. 10,0,-40"),
    footprint: z.string().optional().describe("width,depth meters"),
    rotation_y: z.number().optional(),
    seed: z.number().int().optional(),
    lights: z.boolean().optional(),
    density: z.enum(["low", "medium", "high"]).optional(),
    replace: z.boolean().optional(),
  },
  "district_blockout",
  { annotations: edit_tool },
);

register_tool(
  server,
  "city_blockout",
  [
    "Lay out a multi-district city skeleton as landmark roots ready for a later road pass.",
    "Default mix: downtown, market, park, industrial, residential, parking around center with corridor gaps and avoid_existing landmarks.",
    "districts is an optional comma list of presets or preset:name pairs, e.g. market:market_east,downtown:towers.",
    "Returns district receipts plus road_hints approach points. connect_roads defaults false; set true only if you also want spur roads now.",
  ].join(" "),
  {
    center: z.string().optional().describe("world xyz city center"),
    extent: z.number().optional().describe("half-size of city footprint in meters, default 220"),
    seed: z.number().int().optional(),
    districts: z.string().optional().describe("comma presets or preset:name pairs"),
    names: z.string().optional().describe("optional override names matching districts order"),
    footprints: z.string().optional().describe("flat width,depth pairs"),
    positions: z.string().optional().describe("flat world xyz list, one per district"),
    avoid_existing: z.boolean().optional().describe("default true, do not stamp on existing landmark AABBs"),
    corridor: z.number().optional().describe("meters of gap between districts for future roads, default 28"),
    lights: z.boolean().optional(),
    density: z.enum(["low", "medium", "high"]).optional(),
    replace: z.boolean().optional(),
    connect_roads: z.boolean().optional().describe("default false, roads are a second pass"),
  },
  "city_blockout",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_event_remove",
  "Remove one camera cut event by index, or pass all=true to clear every event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_event_remove",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_spline_add",
  "Add a spline follower event on the second track. During the window from start to end (seconds) the follower entity is driven along its spline by the timeline, so it moves only while the playhead is inside the window and holds at the edges otherwise. follower accepts an entity id or an entity name that has a SplineFollower component.",
  {
    start: z.number().min(0),
    end: z.number().min(0),
    follower: z.union([z.string(), z.number().int()]),
  },
  "sequencer_spline_add",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_spline_update",
  "Change the start, end or follower of an existing spline event by index. Only the arguments you pass change.",
  {
    index: z.number().int().min(0),
    start: z.number().min(0).optional(),
    end: z.number().min(0).optional(),
    follower: z.union([z.string(), z.number().int()]).optional(),
  },
  "sequencer_spline_update",
  { annotations: edit_tool },
);

register_tool(
  server,
  "sequencer_spline_remove",
  "Remove one spline follower event by index, or pass all=true to clear every spline event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_spline_remove",
  { annotations: edit_tool },
);

register_local_tool("restir_radiance_capture", {
  title: "ReSTIR radiance capture",
  description: "Queue a linear EXR of raw ReSTIR diffuse or specular output before denoising and display processing. Diffuse RGB is albedo-demodulated; alpha is a hit-distance guide, not opacity. The file is written asynchronously; use a unique filename and wait for it before reading. Intended for estimator convergence comparisons with r.restir_pt_reference.",
  inputSchema: {
    path: z.string().describe("EXR filename inside the engine screenshots directory"),
    specular: z.boolean().optional(),
  },
  annotations: edit_tool,
}, async (args) => {
  const minimized = await agent_toolkit.minimized_error();
  if (minimized) return tool_result(minimized);
  return tool_result(await send_engine_command("screenshot_take", {
    path: args.path,
    source: args.specular ? "restir_specular" : "restir_diffuse",
  }));
});

async function crop_png(buffer, region, source_path)
{
  const image  = png_decode(buffer);
  const x      = Math.min(image.width - 1, Math.floor(region.x * image.width));
  const y      = Math.min(image.height - 1, Math.floor(region.y * image.height));
  const width  = Math.max(1, Math.min(image.width - x, Math.round(region.width * image.width)));
  const height = Math.max(1, Math.min(image.height - y, Math.round(region.height * image.height)));
  const rgb    = Buffer.alloc(width * height * 3);
  for (let row = 0; row < height; row++)
  {
    for (let column = 0; column < width; column++)
    {
      const source      = ((y + row) * image.width + x + column) * 4;
      const destination = (row * width + column) * 3;
      rgb[destination]     = image.pixels[source];
      rgb[destination + 1] = image.pixels[source + 1];
      rgb[destination + 2] = image.pixels[source + 2];
    }
  }
  const cropped   = png_encode_rgb(width, height, rgb);
  const crop_path = source_path.replace(/\.png$/i, "") + "_crop.png";
  await fs.writeFile(crop_path, cropped);
  return { buffer: cropped, path: crop_path, x, y, width, height };
}

register_local_tool("screenshot_take", {
  title: "screenshot take",
  description: "Request a renderer screenshot and return the target PNG path. If the async save completes within wait_ms, the PNG is also returned as image content. wait_ms only bounds how long to wait for the file; settle_ms delays the capture itself so a camera move, temporal accumulation or a world load can settle first. Pass ui true to capture the whole editor window with its ImGui panels instead of the pre-tonemap scene (same as cvar r.screenshot_ui 1). crop returns a full resolution region instead of the whole frame (x, y, width, height as 0-1 fractions of the image), saved next to the PNG as <name>_crop.png.",
  inputSchema: {
    path: z.string().optional().describe("png path inside the engine screenshots directory"),
    wait_ms: z.number().int().min(0).max(10000).optional().describe("how long to wait for the saved file, default 2500"),
    settle_ms: z.number().int().min(0).max(30000).optional().describe("delay before the capture is requested"),
    ui: z.boolean().optional().describe("capture the full editor window, ui included"),
    crop: z.object({
      x: z.number().min(0).max(1),
      y: z.number().min(0).max(1),
      width: z.number().gt(0).max(1),
      height: z.number().gt(0).max(1),
    }).optional().describe("region to return, as 0-1 fractions of the image"),
  },
  outputSchema: output_schemas.screenshot_take,
  annotations: edit_tool,
}, async (args) => {
  const minimized = await agent_toolkit.minimized_error();
  if (minimized)
  {
    return tool_result(minimized);
  }
  if (args.settle_ms)
  {
    await new Promise((resolve) => setTimeout(resolve, args.settle_ms));
  }
  let requested_path = args.path?.replaceAll("\\", "/");
  if (
    requested_path &&
    (!requested_path.startsWith("cache/mcp/blockout/thumbnails/") || requested_path.split("/").includes(".."))
  )
  {
    requested_path =
      `cache/mcp/blockout/thumbnails/${path.posix.basename(requested_path)}`;
  }
  if (
    requested_path &&
    !requested_path.toLowerCase().endsWith(".png")
  )
  {
    requested_path += ".png";
  }
  let previous_file = null;
  if (requested_path)
  {
    try
    {
      const stat = await fs.stat(local_asset_path(project_root, requested_path));
      previous_file = {
        modified_ms: stat.mtimeMs,
        size: stat.size,
      };
    }
    catch
    {
    }
  }

  const request_started_ms = Date.now();
  // the engine reads r.screenshot_ui when the request is queued, so it can be restored right after
  let previous_ui = null;
  if (args.ui !== undefined)
  {
    const cvar = await send_engine_command("cvar_get", { name: "r.screenshot_ui" });
    previous_ui = cvar.ok ? String(cvar.value ?? "0") : "0";
    await send_engine_command("cvar_set", { name: "r.screenshot_ui", value: args.ui ? "1" : "0" });
  }
  const result = await send_engine_command(
    "screenshot_take",
    { path: requested_path },
  );
  if (previous_ui !== null)
  {
    await send_engine_command("cvar_set", { name: "r.screenshot_ui", value: previous_ui });
  }
  if (!result.ok || !result.path)
  {
    return tool_result(result);
  }

  const wait_ms = args.wait_ms ?? 2500;
  const deadline = Date.now() + wait_ms;
  let image_buffer = null;
  while (Date.now() <= deadline)
  {
    try
    {
      const stat = await fs.stat(result.path);
      const is_fresh = previous_file
        ? (
            stat.mtimeMs > previous_file.modified_ms ||
            stat.size !== previous_file.size
          )
        : stat.mtimeMs >= request_started_ms - 5;
      if (is_fresh)
      {
        image_buffer = await fs.readFile(result.path);
        break;
      }
    }
    catch
    {
    }
    await new Promise((resolve) => setTimeout(resolve, 100));
  }

  let crop = null;
  if (image_buffer && args.crop)
  {
    try
    {
      crop = await crop_png(image_buffer, args.crop, result.path);
      image_buffer = crop.buffer;
    }
    catch (error)
    {
      crop = { error: `crop failed: ${error.message}` };
    }
  }

  const normalized = normalize_result({
    ...result,
    ready: Boolean(image_buffer),
    ...(crop ? { crop: { path: crop.path, x: crop.x, y: crop.y, width: crop.width, height: crop.height, error: crop.error } } : {}),
  });
  const content = [
    {
      type: "text",
      text: JSON.stringify(normalized),
    },
  ];
  if (image_buffer)
  {
    content.push({
      type: "image",
      mimeType: "image/png",
      data: image_buffer.toString("base64"),
    });
  }

  return {
    structuredContent: normalized,
    content,
    isError: false,
  };
});

register_local_tool(
  "scene_visual_review",
  {
    title: "scene visual review",
    description: "Frame a complete entity hierarchy from one or more deliberate perspectives, capture each PNG as MCP image content, then restore the user's camera and selection. Framing fits the hierarchy bounds to the camera FOV.",
    inputSchema: {
      id: z.string().optional(),
      frame: z.boolean().optional(),
      views: z.array(z.enum([
        "perspective",
        "front",
        "back",
        "left",
        "right",
        "top",
      ])).min(1).max(4).optional(),
      padding: z.number().min(1).max(4).optional(),
      include_materials: z.boolean().optional(),
      path: z.string().optional(),
      settle_ms: z.number().int().min(0).max(6000).optional(),
      wait_ms: z.number().int().min(0).max(10000).optional(),
    },
    outputSchema: output_schemas.scene_visual_review,
    annotations: edit_tool,
  },
  async ({
    id,
    frame = true,
    views = [
      "perspective",
      "top",
    ],
    padding = 1.2,
    include_materials = true,
    path,
    settle_ms = 350,
    wait_ms = 5000,
  }) => {
    const context = await send_engine_command(
      "context_snapshot",
    );
    let materials = null;
    if (id && include_materials)
    {
      materials = await send_engine_command(
        "entity_render_materials",
        {
          id,
          include_descendants: true,
        },
      );
    }
    const renderer_debug = await send_engine_command(
      "renderer_debug_get",
    );
    const screenshot_tool = tool_registry.get(
      "screenshot_take",
    );
    const requested_views = frame
      ? views
      : ["current"];
    const review_views = [];
    const image_content = [];
    const original_camera = await send_engine_command(
      "camera_snapshot",
    );
    try
    {
      for (const view of requested_views)
      {
        let camera = await send_engine_command(
          "camera_snapshot",
        );
        if (frame)
        {
          camera = await send_engine_command(
            "viewport_frame",
            {
              id,
              view,
              padding,
            },
          );
        }
        if (!camera.ok)
        {
          return tool_result({
            ...camera,
            context,
            view,
          });
        }
        if (settle_ms > 0)
        {
          await new Promise(
            (resolve) => setTimeout(resolve, settle_ms),
          );
        }

        let review_path = path;
        if (path && requested_views.length > 1)
        {
          review_path = path.toLowerCase().endsWith(".png")
            ? `${path.slice(0, -4)}_${view}.png`
            : `${path}_${view}.png`;
        }
        const screenshot_result =
          await screenshot_tool.handler({
            path: review_path,
            wait_ms,
          });
        const screenshot =
          screenshot_result.structuredContent ??
          {
            ok: false,
            error: "missing screenshot result",
          };
        review_views.push({
          view,
          camera,
          screenshot,
        });
        image_content.push(
          ...(screenshot_result.content ?? []).filter(
            (entry) => entry.type === "image",
          ),
        );
      }
      const first_view = review_views[0] ?? {};
      const evidence_ok =
        Boolean(context.ok) &&
        (!materials || Boolean(materials.ok)) &&
        Boolean(renderer_debug.ok) &&
        review_views.length === requested_views.length &&
        review_views.every((review) =>
          Boolean(review.camera?.ok) &&
          Boolean(review.screenshot?.ok) &&
          Boolean(review.screenshot?.ready),
        );
      const structured = normalize_result({
        ok: evidence_ok,
        error: evidence_ok
          ? undefined
          : "visual review evidence is incomplete",
        context,
        camera: first_view.camera,
        materials,
        renderer_debug,
        screenshot: first_view.screenshot,
        views: review_views,
      });
      const content = [
        {
          type: "text",
          text: JSON.stringify(structured),
        },
        ...image_content,
      ];

      return {
        structuredContent: structured,
        content,
        isError: !structured.ok,
      };
    }
    finally
    {
      if (original_camera.ok)
      {
        const restore_target = original_camera.position.map(
          (value, index) =>
            value + original_camera.forward[index],
        );
        await send_engine_command(
          "camera_set_view",
          {
            position: original_camera.position,
            target: restore_target,
          },
        );
      }
      const selected_ids =
        context.selection?.selected_ids ?? [];
      await send_engine_command(
        "selection_update",
        { action: "clear" },
      );
      for (const selected_id of selected_ids)
      {
        await send_engine_command(
          "selection_update",
          {
            action: "add",
            id: selected_id,
          },
        );
      }
    }
  },
);

register_local_tool(
  "scene_plan_suggest",
  {
    title: "scene plan suggest",
    description: "Suggest a complete metric semantic scene plan from a structured design brief template. Review and pass the returned plan to scene_plan_create.",
    inputSchema: {
      prompt: z.string().min(1),
      template_name:
        z.enum(design_template_names).optional(),
      root_name: z.string().min(1).optional(),
      overrides: z.record(
        z.string(),
        z.any(),
      ).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async ({
    prompt,
    template_name,
    root_name,
    overrides = {},
  }) => {
    const brief = create_design_brief(
      prompt,
      {
        ...overrides,
        template_name,
        root_name,
      },
    );
    const plan = suggest_scene_plan(brief);
    return tool_result({
      ok: plan.ok !== false,
      brief,
      plan,
    });
  },
);

register_local_tool(
  "scene_plan_create",
  {
    title: "scene plan create",
    description: "Create and validate a generic semantic environment plan before geometry is built. Plans define scale reference, purposeful zones, element roles and expected dimensions, support modes, spatial relationships, and lighting intent without baking in a specific environment type.",
    inputSchema: scene_plan_input,
    outputSchema: output_schemas.scene_plan,
    annotations: edit_tool,
  },
  async (args) => {
    const result = await create_scene_plan(
      args,
      await current_scene_plan_namespace(),
    );
    return tool_result(result);
  },
);

register_local_tool(
  "scene_plan_get",
  {
    title: "scene plan get",
    description: "Read the latest validated generic scene plan for a root name.",
    inputSchema: {
      root_name: z.string().min(1),
    },
    outputSchema: output_schemas.scene_plan,
    annotations: read_only,
  },
  async ({ root_name }) => {
    const result = await read_scene_plan(
      await current_scene_plan_namespace(),
      root_name,
    );
    return tool_result(result);
  },
);

register_local_tool(
  "scene_layout_audit",
  {
    title: "scene layout audit",
    description: "Audit a built environment against its generic semantic plan. Checks expected real-world scale, zone containment, ground or surface support, declared spatial relationships, active calibrated lights, shadowing, and light coverage.",
    inputSchema: {
      id: z.string(),
      root_name: z.string().min(1),
    },
    outputSchema: output_schemas.scene_layout_audit,
    annotations: read_only,
  },
  async (args) => {
    const result = await audit_scene_layout(
      send_engine_command,
      {
        ...args,
        namespace:
          await current_scene_plan_namespace(),
      },
    );
    return tool_result(result);
  },
);

register_local_tool(
  "scene_quality_audit",
  {
    title: "scene quality audit",
    description: "Deterministically audit a completed scene or focused prop. Use profile prop for a cheap renderable and material gate without scene-scale, lighting, advanced-mesh, spatial, or per-part collision requirements.",
    inputSchema: {
      id: z.string(),
      profile: z.enum([
        "generic",
        "room",
        "storefront",
        "gas_station",
        "airport",
        "warehouse",
        "road",
        "prop",
      ]).optional(),
      required_features: z.array(z.string()).max(20).optional(),
      min_entities: z.number().int().min(1).max(5000).optional(),
      max_default_material_ratio: z.number().min(0).max(1).optional(),
      min_unique_materials: z.number().int().min(1).max(100).optional(),
      min_advanced_mesh_ratio: z.number().min(0).max(1).optional(),
      require_light: z.boolean().optional(),
      scene_type: z.enum([
        "generic",
        "room",
        "storefront",
        "gas_station",
        "airport",
        "warehouse",
        "road",
        "prop",
      ]).optional(),
      planned_element_count:
        z.number().int().min(1).max(1000).optional(),
      required_roles: z.array(
        z.string().min(1),
      ).max(32).optional(),
      max_duplicate_geometry:
        z.number().int().min(0).max(1000).optional(),
      min_collision_ratio: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.scene_quality_audit,
    annotations: read_only,
  },
  async (args) => {
    const result = await audit_scene_quality(
      send_engine_command,
      args,
    );
    return tool_result(result);
  },
);

register_tool(
  server,
  "world_load",
  "Load an absolute .world file path.",
  {
    path: z.string(),
  },
  "world_load",
  { annotations: destructive_tool },
);

register_tool(
  server,
  "world_save",
  "Save the current world and automatically prune owned meshes, materials and textures that the world no longer references.",
  {
    path: z.string().optional(),
  },
  "world_save",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "world_resources_clean",
  "Save the current world, remove unreferenced assets owned by this world, include removals from the immediately preceding automatic save, and report any files that could not be deleted.",
  {},
  "world_resources_clean",
  {
    annotations: destructive_tool,
    outputSchema: output_schemas.generic,
  },
);

register_tool(
  server,
  "world_set_environment",
  "Set world time of day, wind, puddliness, rain, or description in edit mode. puddliness 0 to 1 pools standing water on terrain and roads, low spots fill first. rain 0 to 1 is stored on the directional light: clouds close in, exposed surfaces soak within seconds, puddles fill over about a minute, drops fall around the camera and rain is heard; covered areas stay dry.",
  {
    time_of_day: z.number().min(0).max(1).optional().describe("fraction of the UTC day (0.5 is 12:00 UTC, local solar time is UTC plus longitude / 15 hours); also rotates the directional light"),
    wind: vector3.optional(),
    puddliness: z.number().min(0).max(1).optional(),
    rain: z.number().min(0).max(1).optional(),
    description: z.string().optional(),
  },
  "world_set_environment",
  { annotations: edit_tool, outputSchema: output_schemas.world_summary },
);

register_tool(
  server,
  "world_raycast",
  "Cast a ray against static world physics and return the hit position, normal, distance, and entity.",
  {
    origin: vector3,
    direction: vector3,
    max_distance: z.number().positive().optional(),
  },
  "world_raycast",
  { annotations: read_only, outputSchema: output_schemas.world_raycast },
);

register_local_tool(
  "world_raycast_grid",
  {
    description: "Cast a grid of downward rays over a rectangle in a frame rotated by yaw_degrees around center (local u along the rotated x axis, v along the rotated z axis) and report what each ray hit. Use it to audit ground coverage, e.g. find spots where terrain tiles poke through an authored surface. Returns per-entity hit counts, the hits whose entity name matches flag_pattern (default terrain tiles) and the misses.",
    inputSchema: {
      center: vector3,
      yaw_degrees: z.number().optional(),
      u_range: z.tuple([z.number(), z.number()]),
      v_range: z.tuple([z.number(), z.number()]),
      step: z.number().positive(),
      origin_y: z.number().optional(),
      max_distance: z.number().positive().optional(),
      flag_pattern: z.string().optional(),
      include_all: z.boolean().optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async ({ center, yaw_degrees = 0, u_range, v_range, step, origin_y, max_distance, flag_pattern = "^(tile_|terrain_detail_|terrain)", include_all = false }) =>
  {
    const count_u = Math.floor((u_range[1] - u_range[0]) / step) + 1;
    const count_v = Math.floor((v_range[1] - v_range[0]) / step) + 1;
    if (count_u * count_v > 4096)
    {
      return tool_result(structured_error(`grid has ${count_u * count_v} rays, the limit is 4096, raise step`, { code: "invalid_arguments" }));
    }

    const yaw = (yaw_degrees * Math.PI) / 180;
    const cos_yaw = Math.cos(yaw);
    const sin_yaw = Math.sin(yaw);
    const start_y = origin_y ?? center[1] + 100;
    const distance = max_distance ?? start_y - center[1] + 200;
    const flag = new RegExp(flag_pattern);
    const counts = {};
    const flagged = [];
    const misses = [];
    const samples = [];
    for (let i = 0; i < count_u; i++)
    {
      for (let j = 0; j < count_v; j++)
      {
        const u = u_range[0] + i * step;
        const v = v_range[0] + j * step;
        const x = center[0] + cos_yaw * u + sin_yaw * v;
        const z = center[2] - sin_yaw * u + cos_yaw * v;
        const hit = await send_engine_command("world_raycast", { origin: [x, start_y, z], direction: [0, -1, 0], max_distance: distance });
        const sample = { u, v, x: +x.toFixed(2), z: +z.toFixed(2) };
        if (!hit?.ok || !hit.hit)
        {
          misses.push(sample);
          continue;
        }

        const name = hit.entity_name ?? "";
        sample.y = +hit.position[1].toFixed(3);
        sample.entity = name;
        sample.entity_id = hit.entity_id;
        counts[name] = (counts[name] ?? 0) + 1;
        if (flag.test(name))
        {
          flagged.push(sample);
        }
        if (include_all)
        {
          samples.push(sample);
        }
      }
    }

    return tool_result({ ok: true, rays: count_u * count_v, hit_counts: counts, flagged_count: flagged.length, flagged, misses, ...(include_all ? { samples } : {}) });
  },
);

register_tool(
  server,
  "entity_snap",
  "Snap an entity hierarchy against static floor, ceiling, wall, or arbitrary surface geometry using its rendered bounds. Surface and wall modes can align orientation to the hit normal.",
  {
    id: z.string(),
    mode: z.enum([
      "floor",
      "ceiling",
      "wall",
      "surface",
    ]),
    target: vector3.optional(),
    origin: vector3.optional(),
    direction: vector3.optional(),
    offset: z.number().optional(),
    align_to_surface: z.boolean().optional(),
    max_distance: z.number().positive().max(10000).optional(),
  },
  "entity_snap",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.entity_snap,
  },
);

register_tool(
  server,
  "entity_spatial_snapshot",
  "Return generic spatial evidence for an entity hierarchy: world render bounds, subtree bounds, components, tags, and downward support gaps. Use this to validate scale, grounding, relationships, and layout without domain-specific assumptions.",
  {
    id: z.string(),
    include_descendants: z.boolean().optional(),
    limit: z.number().int().min(1).max(5000).optional(),
    offset: z.number().int().min(0).max(100000).optional(),
  },
  "entity_spatial_snapshot",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity_spatial_snapshot,
  },
);

register_tool(
  server,
  "entity_list",
  "List entities (id, name, parent_id, component names) without transforms. Paginated; prefer entity_find to resolve a named entity.",
  {
    limit: z.number().int().min(1).max(1000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "entity_list",
  { annotations: read_only, outputSchema: output_schemas.entity_list },
);

register_tool(
  server,
  "entity_find",
  "Find entities by name and/or tag without listing the whole scene. Tags mark roles, e.g. car parts carry wheel, wheel_front, wheel_left tags.",
  {
    name: z.string().optional(),
    tag: z.string().optional(),
    match: z.enum(["exact", "contains"]).optional(),
    limit: z.number().int().min(1).max(100).optional(),
  },
  "entity_find",
  { annotations: read_only, outputSchema: output_schemas.entity_find },
);

register_tool(
  server,
  "entity_find_by_component",
  "Find entities that have a specific component type.",
  {
    type: z.string().optional(),
    component_type: z.string().optional(),
    limit: z.number().int().min(1).max(1000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "entity_find_by_component",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity_list,
    map_args: (args) => {
      const raw = args.type ?? args.component_type;
      if (raw === undefined) {
        throw new Error("missing type");
      }
      const type = String(raw).toLowerCase();
      if (!component_type.options.includes(type)) {
        throw new Error(`unknown component type '${raw}', expected one of ${component_type.options.join(", ")}`);
      }
      return { type, limit: args.limit, offset: args.offset };
    },
  },
);

register_tool(
  server,
  "entity_resolve",
  "Resolve one entity by id, name, or current selection and return a compact entity receipt.",
  {
    id: z.string().optional(),
    name: z.string().optional(),
    selected: z.boolean().optional(),
  },
  "entity_resolve",
  { annotations: read_only, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "entity_get",
  "Read a single entity by id or name.",
  {
    id: z.string().optional(),
    entity: z.string().optional(),
    name: z.string().optional(),
  },
  "entity_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.entity,
    map_args: (args) => {
      const id = args.id ?? args.entity ?? args.name;
      if (id === undefined) {
        throw new Error("missing id");
      }
      return { id: String(id) };
    },
  },
);

register_tool(server, "selection_get", "Read the selected entity ids.", {}, "selection_get", {
  annotations: read_only,
  outputSchema: output_schemas.selection_get,
});

register_tool(
  server,
  "selection_update",
  "Update editor selection: clear, set/add/remove/toggle one entity, or set selection by component type.",
  {
    action: z.enum(["clear", "set", "add", "remove", "toggle", "set_by_component"]),
    id: z.string().optional(),
    type: component_type.optional(),
  },
  "selection_update",
  { annotations: edit_tool, outputSchema: output_schemas.selection_get },
);

register_tool(server, "component_types", "List valid Spartan component type names.", {}, "component_types", {
  annotations: read_only,
  outputSchema: output_schemas.component_types,
});

register_tool(server, "primitive_types", "List valid Spartan built-in primitive mesh names and aliases.", {}, "primitive_types", {
  annotations: read_only,
  outputSchema: output_schemas.primitive_types,
});

register_tool(
  server,
  "entity_create_empty",
  "Create an empty entity in edit mode.",
  {
    name: z.string().optional(),
    parent_id: z.string().optional(),
    position: vector3.optional(),
    rotation_euler: vector3.optional(),
    scale: vector3.optional(),
    active: z.boolean().optional(),
    transient: z.boolean().optional(),
    ...entity_identity_args,
  },
  "entity_create_empty",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_local_tool(
  "entity_create_light",
  {
    title: "entity create light",
    description: [
      "Create a fully initialized light in one call. Always prefer this over entity_create_empty + entity_add_component light + component_set.",
      "intensity is lux for directional and lumens for point/spot/area. Visible blockout defaults: point/spot 8500, area 12000, directional 120000.",
      "Values below the per-type floor are replaced with calibrated defaults unless calibrated is false.",
      "Also initializes color, temperature, range, angle_degrees, area size, shadows, and draw/shadow distances for the light type.",
    ].join(" "),
    inputSchema: light_create_args,
    outputSchema: output_schemas.entity,
    annotations: edit_tool,
  },
  async (args) => tool_result(
    await send_engine_command("entity_create_light", args),
  ),
);

register_local_tool(
  "entity_create_light_batch",
  {
    title: "entity create light batch",
    description: "Create up to 64 calibrated lights in one native engine request. Returns completed lights and a failed index if an item fails.",
    inputSchema: {
      items: z.array(
        z.object(light_create_args),
      ).min(1).max(64),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) => {
    const args = {
      count: items.length,
    };
    const keys = Object.keys(light_create_args);
    for (let index = 0; index < items.length; index++)
    {
      for (const key of keys)
      {
        if (
          items[index][key] !== undefined &&
          items[index][key] !== null
        )
        {
          args[`item_${index}_${key}`] =
            items[index][key];
        }
      }
    }
    return tool_result(
      await send_engine_command(
        "entity_create_light_batch",
        args,
      ),
    );
  },
);

register_local_tool(
  "lights_calibrate",
  {
    title: "lights calibrate",
    description: [
      "Calibrate every light in the scene, or lights under an optional parent, using photometric defaults based on light type and entity name role.",
      "Sets color, temperature, intensity, range, and type-specific fields. Specialty car lights stay intentionally dim: brake ~180 lm, exhaust ~90 lm, headlights ~3200 lm.",
      "Blockout/yard/warehouse/canopy lights use visible lumen defaults. Prefer this over execute_lua or many component_set calls.",
    ].join(" "),
    inputSchema: {
      parent_id: z.string().optional().describe("optional parent entity id; when set, only lights under that hierarchy are calibrated"),
      limit: z.number().int().min(1).max(1000).optional(),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async (args) => {
    const limit = args.limit ?? 1000;
    const found = await send_engine_command("entity_find_by_component", { type: "light", limit });
    if (!found.ok)
    {
      return tool_result(found);
    }

    const entities = Array.isArray(found.entities) ? found.entities : [];
    const role_counts = {};
    const updated = [];
    let skipped = 0;

    for (const entity of entities)
    {
      const id = entity?.id;
      if (!id)
      {
        skipped++;
        continue;
      }

      if (args.parent_id)
      {
        let current = entity;
        let under_parent = current.id === args.parent_id;
        let guard = 0;
        while (!under_parent && current?.parent_id && guard < 32)
        {
          if (current.parent_id === args.parent_id)
          {
            under_parent = true;
            break;
          }
          const parent = await send_engine_command("entity_get", { id: current.parent_id });
          if (!parent.ok || !parent.entity)
          {
            break;
          }
          current = parent.entity;
          under_parent = current.id === args.parent_id;
          guard++;
        }
        if (!under_parent)
        {
          skipped++;
          continue;
        }
      }

      const component = await send_engine_command("component_get", { id, type: "light" });
      if (!component.ok)
      {
        skipped++;
        continue;
      }

      const properties = component.component?.properties ?? component.properties ?? {};
      const plan = calibrate_existing_light(entity.name, properties);
      const items = Object.entries(plan.updates).map(([property, value]) => ({ property, value }));
      if (items.length === 0)
      {
        skipped++;
        continue;
      }

      const mapped = {
        id,
        type: "light",
        count: items.length,
      };
      for (let i = 0; i < items.length; i++)
      {
        mapped[`property_${i}`] = items[i].property;
        mapped[`value_${i}`] = items[i].value;
      }

      const result = await send_engine_command("component_set_batch", mapped);
      if (!result.ok)
      {
        return tool_result({
          ...result,
          updated_count: updated.length,
          skipped_count: skipped,
          role_counts,
          failed_id: id,
        });
      }

      role_counts[plan.role] = (role_counts[plan.role] ?? 0) + 1;
      updated.push({ id, name: entity.name, role: plan.role, light_type: plan.light_type, intensity: plan.updates.intensity, range: plan.updates.range });
    }

    return tool_result({
      ok: true,
      updated_count: updated.length,
      skipped_count: skipped,
      role_counts,
      updated: updated.slice(0, 32),
    });
  },
);

register_tool(
  server,
  "entity_create_primitive",
  "Create a primitive render entity in edit mode with static matching collision by default, plus optional transform, parent, material, and physics overrides.",
  primitive_create_args,
  "entity_create_primitive",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_local_tool(
  "mesh_geometry_capabilities",
  {
    title: "mesh geometry capabilities",
    description: "Report procedural geometry, modifier, UV, opening, material, collision, and boolean capabilities with honest availability status.",
    inputSchema: {},
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async () => tool_result({
    ok: true,
    generators: parametric_shape.options,
    modifiers: [
      "taper",
      "bend",
      "mirror",
      "shell",
      "linear_array",
      "radial_array",
    ],
    uv_projection: [
      "planar",
      "box",
      "cylindrical",
    ],
    uv_seam_splitting: [
      "box",
    ],
    openings: {
      available: true,
      generators: [
        "wall_opening",
        "wall_openings",
      ],
      watertight_parts: true,
    },
    profiles: {
      concave_extrusion: true,
      arbitrary_holes: false,
      variable_loft: true,
      variable_sweep_scale: true,
      variable_sweep_twist: true,
    },
    material_assignment: {
      per_compound_part: true,
      generated_face_slots: false,
    },
    collision: {
      generated_mesh: true,
      generated_convex: true,
      tool: "mesh_physics_bind",
    },
    booleans: {
      union: {
        available: false,
        alternative: "compound_create",
      },
      subtract: {
        available: false,
        alternative: "wall_opening",
      },
      intersect: {
        available: false,
      },
    },
  }),
);

register_local_tool(
  "mesh_generate",
  {
    title: "mesh generate",
    description: "Generate, modify, save, and cache one bounded procedural mesh. Includes boxes, planes, spheres, ellipsoids, hemispheres, cylinders, cones, frustums, arcs, sectors, disks, rings, tubes, architectural openings, profiles, lofts and sweeps, shell, arrays, deformations, and UV projection.",
    inputSchema: parametric_mesh_args,
    annotations: edit_tool,
    outputSchema: output_schemas.parametric_mesh,
  },
  async (args) => {
    try
    {
      validate_parametric_mesh_args(args);
    }
    catch (error)
    {
      return tool_result(
        structured_error(
          error.message,
          { code: "invalid_arguments" },
        ),
      );
    }

    return tool_result(
      await send_engine_command(
        "mesh_generate",
        engine_mesh_args(args),
      ),
    );
  },
);

register_local_tool(
  "mesh_generate_batch",
  {
    title: "mesh generate batch",
    description: "Generate, save, and cache up to 32 parametric meshes in one native engine request.",
    inputSchema: {
      items: z.array(
        z.object(parametric_mesh_args),
      ).min(1).max(32),
    },
    outputSchema: output_schemas.parametric_mesh_batch,
    annotations: edit_tool,
  },
  async ({ items }) => {
    try
    {
      for (const item of items)
      {
        validate_parametric_mesh_args(item);
      }
    }
    catch (error)
    {
      return tool_result(
        structured_error(
          error.message,
          { code: "invalid_arguments" },
        ),
      );
    }

    const args = { count: items.length };
    for (const [index, item] of items.entries())
    {
      for (const [key, value] of Object.entries(engine_mesh_args(item)))
      {
        if (value !== undefined && value !== null)
          args[`item_${index}_${key}`] = value;
      }
    }
    const result = await send_engine_command("mesh_generate_batch", args);
    if (result.ok)
    {
      const generated_items =
        result.generated ??
        result.resources ??
        [];
      result.asset_registrations = [];
      for (
        let index = 0;
        index < items.length;
        index++
      )
      {
        const constrained_item =
          constrain_generated_resources(
            "mesh_generate",
            items[index],
            (await acquire_resource_directory()) ??
              world_resource_directory(),
          );
        const registration =
          await auto_register_world_asset(
            project_root,
            await acquire_resource_directory(),
            "mesh_generate",
            constrained_item,
            generated_items[index] ?? {
              ok: true,
              resource: {
                path: constrained_item.path,
              },
            },
          );
        if (registration)
        {
          result.asset_registrations.push(registration);
        }
      }
    }
    return tool_result(result);
  },
);

register_tool(
  server,
  "mesh_raw_create",
  "Create, save, and cache an immutable mesh from explicit vertex and index data. Intended for focused reusable asset authoring.",
  {
    path: z.string().optional(),
    name: z.string().optional(),
    positions: z.union([
      z.array(z.number()).min(9),
      z.array(vector3).min(3),
    ]),
    indices: z.array(z.number().int().min(0)).min(3),
    normals: z.union([
      z.array(z.number()),
      z.array(vector3),
    ]).optional(),
    uv0: z.union([
      z.array(z.number()),
      z.array(vector2),
    ]).optional(),
  },
  "mesh_raw_create",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.parametric_mesh,
  },
);

register_tool(
  server,
  "mesh_raw_get",
  "Read explicit vertex, index, normal, UV, and tangent data from a cached or file-backed reusable mesh.",
  {
    path: z.string().optional(),
    name: z.string().optional(),
    sub_mesh: z.number().int().min(0).optional(),
    max_vertices: z.number().int().min(1).max(25000).optional(),
    max_indices: z.number().int().min(3).max(75000).optional(),
  },
  "mesh_raw_get",
  {
    annotations: read_only,
    outputSchema: output_schemas.generic,
  },
);

register_tool(
  server,
  "render_set_mesh",
  "Assign a cached or file-backed mesh to an entity render component. The render component is created when absent. Supports generated meshes and imported meshes with a sub-mesh index.",
  {
    id: z.string(),
    mesh: z.string(),
    sub_mesh_index: z.number().int().min(0).optional(),
    material: z.string().optional(),
  },
  "render_set_mesh",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.render_set_mesh,
  },
);

async function bind_mesh_physics(args) {
    const render = await send_engine_command(
      "render_set_mesh",
      {
        id: args.id,
        mesh: args.mesh,
        material: args.material,
      },
    );
    if (!render.ok)
    {
      return render;
    }
    const has_physics =
      render.entity?.components?.includes("physics") ??
      false;
    if (!has_physics)
    {
      const added = await send_engine_command(
        "entity_add_component",
        {
          id: args.id,
          type: "physics",
        },
      );
      if (!added.ok)
      {
        return added;
      }
    }
    const properties = [
      ["body_type", args.body_type ?? "mesh_convex"],
      ["static", args.static ?? true],
      ["kinematic", args.kinematic ?? false],
      ["mass", args.mass ?? 1],
      ["friction", args.friction ?? 0.5],
      ["restitution", args.restitution ?? 0],
    ];
    const physics_args = {
      id: args.id,
      type: "physics",
      count: properties.length,
    };
    for (
      let index = 0;
      index < properties.length;
      index++
    )
    {
      physics_args[`property_${index}`] =
        properties[index][0];
      physics_args[`value_${index}`] =
        properties[index][1];
    }
    const physics = await send_engine_command(
      "component_set_batch",
      physics_args,
    );
    return {
      ...physics,
      render,
    };
}

register_local_tool(
  "mesh_physics_bind",
  {
    title: "mesh physics bind",
    description: "Assign a generated or imported mesh and bind static convex collision by default in one edit operation.",
    inputSchema: {
      id: z.string(),
      mesh: z.string(),
      material: z.string().optional(),
      body_type: z.enum([
        "mesh",
        "mesh_convex",
      ]).optional(),
      static: z.boolean().optional(),
      kinematic: z.boolean().optional(),
      mass: z.number().positive().optional(),
      friction: z.number().min(0).optional(),
      restitution: z.number().min(0).max(1).optional(),
    },
    annotations: edit_tool,
    outputSchema: output_schemas.generic,
  },
  async (args) => tool_result(
    await bind_mesh_physics(args),
  ),
);

register_local_tool(
  "entity_create_primitive_batch",
  {
    title: "entity create primitive batch",
    description: "Create many primitive render entities with static matching collision by default. Preferred for blockouts, rooms, props, and repeated geometry; keep count under 64.",
    inputSchema: {
      items: z.array(z.object(primitive_create_args)).min(1).max(64),
    },
    outputSchema: output_schemas.batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) => {
    const args = { count: items.length };
    const keys = Object.keys(primitive_create_args);
    for (let i = 0; i < items.length; i++) {
      for (const key of keys) {
        if (items[i][key] !== undefined && items[i][key] !== null) {
          args[`item_${i}_${key}`] = items[i][key];
        }
      }
    }

    const result = await send_engine_command("entity_create_primitive_batch", args);
    return tool_result({
      ...result,
      created_count: result.created_count ?? result.created?.length ?? 0,
    });
  },
);

register_local_tool(
  "compound_create",
  {
    title: "compound create",
    description: "Create an editable compound object from parametric or cached mesh parts with per-part materials and transforms. Parts have no collision unless with_physics (or collision) or body_type is set, then static convex by default. Optionally save the hierarchy as a prefab.",
    inputSchema: {
      name: z.string(),
      parent_id: z.string().optional(),
      position: vector3.optional().describe("root position, local to parent_id unless space is world; part positions are always local to the root"),
      rotation_euler: vector3.optional(),
      scale: vector3.optional(),
      space: transform_space,
      asset_directory: z.string().optional().describe("generated mesh directory, always constrained to cache/mcp/blockout/meshes"),
      prefab_path: z.string().optional(),
      parts: z.array(
        z.object(compound_part_args),
      ).min(1).max(64),
    },
    outputSchema: output_schemas.compound_create,
    annotations: edit_tool,
  },
  async ({
    name,
    parent_id,
    position,
    rotation_euler,
    scale,
    space,
    asset_directory = "cache/mcp/blockout/meshes",
    prefab_path,
    parts,
  }) => {
    const root_result = await send_engine_command(
      "entity_create_empty",
      { name, parent_id },
    );
    if (!root_result.ok)
    {
      return tool_result(root_result);
    }

    let root = root_result.entity;
    if (position || rotation_euler || scale)
    {
      const transform_result = await send_engine_command(
        "entity_set_transform",
        {
          id: root.id,
          position,
          rotation_euler,
          scale,
          space,
        },
      );
      if (!transform_result.ok)
      {
        return tool_result({
          ...transform_result,
          root,
          completed_parts: [],
        });
      }
      root = transform_result.entity ?? root;
    }

    const completed_parts = [];
    const directory = asset_directory.replace(/[\\/]+$/g, "");
    for (let i = 0; i < parts.length; i++)
    {
      const part = parts[i];
      if (Boolean(part.mesh) === Boolean(part.shape))
      {
        return tool_result({
          ok: false,
          error: "each compound part requires exactly one of mesh or shape",
          failed_index: i,
          root,
          completed_parts,
        });
      }

      let mesh = part.mesh;
      let generated = null;
      if (part.shape)
      {
        const signature = Object.fromEntries(
          Object.keys(compound_geometry_args)
            .filter((key) => key !== "reuse_existing")
            .map((key) => [key, part[key]]),
        );
        try
        {
          validate_parametric_mesh_args(signature);
        }
        catch (error)
        {
          return tool_result({
            ok: false,
            error: error.message,
            code: "invalid_arguments",
            failed_index: i,
            root,
            completed_parts,
          });
        }

        const uses_generated_path = !part.mesh_path;
        const path = part.mesh_path ??
          `${directory}/${safe_asset_name(name)}_${i}_${safe_asset_name(part.name)}_${short_hash(signature)}.mesh`;
        generated = await send_engine_command(
          "mesh_generate",
          engine_mesh_args({
            ...signature,
            path,
            reuse_existing: uses_generated_path ||
              Boolean(part.reuse_existing),
          }),
        );
        if (!generated.ok)
        {
          return tool_result({
            ...generated,
            failed_index: i,
            root,
            completed_parts,
          });
        }
        mesh = generated.resource?.path ?? path;
      }

      const child_result = await send_engine_command(
        "entity_create_empty",
        {
          name: part.name,
          parent_id: root.id,
        },
      );
      if (!child_result.ok)
      {
        return tool_result({
          ...child_result,
          failed_index: i,
          root,
          completed_parts,
        });
      }

      const child = child_result.entity;
      if (
        part.position ||
        part.rotation_euler ||
        part.scale
      )
      {
        const transform_result = await send_engine_command(
          "entity_set_transform",
          {
            id: child.id,
            position: part.position,
            rotation_euler: part.rotation_euler,
            scale: part.scale,
          },
        );
        if (!transform_result.ok)
        {
          return tool_result({
            ...transform_result,
            failed_index: i,
            root,
            completed_parts,
          });
        }
      }

      const collision_requested =
        part.with_physics === true ||
        part.collision === true ||
        Boolean(part.body_type);
      const render_result = collision_requested
        ? await bind_mesh_physics({
          id: child.id,
          mesh,
          material: part.material,
          body_type: part.body_type ?? "mesh_convex",
          static: part.physics_static ?? true,
          kinematic: part.physics_kinematic ?? false,
          mass: part.physics_mass ?? 1,
          friction: part.physics_friction ?? 0.5,
          restitution: part.physics_restitution ?? 0,
        })
        : await send_engine_command(
          "render_set_mesh",
          {
            id: child.id,
            mesh,
            material: part.material,
          },
        );
      if (!render_result.ok)
      {
        return tool_result({
          ...render_result,
          failed_index: i,
          root,
          completed_parts,
        });
      }

      completed_parts.push({
        entity: child,
        mesh,
        generated,
      });
    }

    let prefab = null;
    if (prefab_path)
    {
      prefab = await send_engine_command(
        "prefab_save",
        {
          id: root.id,
          path: prefab_path,
        },
      );
      if (!prefab.ok)
      {
        return tool_result({
          ...prefab,
          root,
          completed_parts,
        });
      }
    }

    return tool_result({
      ok: true,
      root,
      completed_parts,
      completed_count: completed_parts.length,
      prefab,
    });
  },
);

register_local_tool(
  "construction_grammar_suggest",
  {
    title: "construction grammar suggest",
    description: "Rank reusable construction assemblies for a semantic purpose before creating geometry.",
    inputSchema: {
      purpose: z.string().min(1),
      limit: z.number().int().min(1).max(8).optional(),
    },
    annotations: read_only,
  },
  async ({ purpose, limit }) => tool_result({
    ok: true,
    suggestions: suggest_construction_grammars(
      purpose,
      limit ?? 5,
    ),
  }),
);

register_local_tool(
  "construction_grammar_create",
  {
    title: "construction grammar create",
    description: "Create an editable reusable assembly from a construction grammar, including openings, roofs, circulation, frames, facades, room shells, storefront bays, warehouse bays, and boarding gates.",
    inputSchema: {
      grammar: z.enum(construction_grammar_names),
      name: z.string().min(1),
      parent_id: z.string().optional(),
      position: vector3.optional(),
      rotation_euler: vector3.optional(),
      scale: vector3.optional(),
      size: positive_vector3.optional(),
      rows: z.number().int().min(1).max(5).optional(),
      columns: z.number().int().min(1).max(8).optional(),
      count: z.number().int().min(1).max(32).optional(),
      spacing: z.number().positive().optional(),
      thickness: z.number().positive().optional(),
      pitch_degrees: z.number().min(8).max(65).optional(),
      step_count: z.number().int().min(2).max(32).optional(),
      support_style: z.enum([
        "square",
        "round",
      ]).optional(),
      path_points: z.array(vector3).min(2).max(32).optional(),
      snap_mode: z.enum([
        "floor",
        "wall",
        "ceiling",
        "surface",
      ]).optional(),
      snap_target: vector3.optional(),
      snap_offset: z.number().optional(),
      align_to_surface: z.boolean().optional(),
      primary_material: z.string().optional(),
      secondary_material: z.string().optional(),
      accent_material: z.string().optional(),
      glass_material: z.string().optional(),
      emissive_material: z.string().optional(),
      asset_directory: z.string().optional(),
      prefab_path: z.string().optional(),
    },
    outputSchema: output_schemas.construction_grammar,
    annotations: edit_tool,
  },
  async (args) => {
    let grammar;
    try
    {
      grammar = build_construction_grammar(args);
    }
    catch (error)
    {
      return tool_result(
        structured_error(
          error.message,
          {
            code: "invalid_arguments",
          },
        ),
      );
    }

    const compound_tool = tool_registry.get(
      "compound_create",
    );
    const compound_result = await compound_tool.handler({
      name: args.name,
      parent_id: args.parent_id,
      position: args.position,
      rotation_euler: args.rotation_euler,
      scale: args.scale,
      asset_directory: args.asset_directory,
      prefab_path: args.prefab_path,
      parts: grammar.parts,
    });
    const compound =
      compound_result.structuredContent ?? {
        ok: false,
        error: "construction grammar compound result is missing",
      };
    let snap = null;
    if (
      compound.ok &&
      compound.root?.id &&
      args.snap_mode
    )
    {
      snap = await send_engine_command(
        "entity_snap",
        {
          id: compound.root.id,
          mode: args.snap_mode,
          target: args.snap_target,
          offset: args.snap_offset,
          align_to_surface:
            args.align_to_surface,
        },
      );
      if (!snap.ok)
      {
        return tool_result({
          ...snap,
          root: compound.root,
          completed_parts:
            compound.completed_parts,
          completed_count:
            compound.completed_count,
          grammar: grammar.metadata,
        });
      }
    }
    return tool_result({
      ...compound,
      grammar: grammar.metadata,
      snap,
    });
  },
);

register_local_tool(
  "detail_pattern_create",
  {
    title: "detail pattern create",
    description: "Create reusable high-frequency scene details as one editable compound object. Patterns include keyboard keys, drawers, slats, books, buttons, cables, cushions, and wall trim.",
    inputSchema: {
      pattern: z.enum([
        "keyboard_keys",
        "drawers",
        "slats",
        "books",
        "buttons",
        "cable",
        "cushions",
        "wall_trim",
      ]),
      name: z.string(),
      parent_id: z.string().optional(),
      position: vector3.optional(),
      rotation_euler: vector3.optional(),
      count: z.number().int().min(1).max(64).optional(),
      rows: z.number().int().min(1).max(8).optional(),
      columns: z.number().int().min(1).max(16).optional(),
      spacing: z.number().positive().optional(),
      size: vector3.optional(),
      path_points: z.array(vector3).min(2).max(64).optional(),
      material: z.string().optional(),
      accent_material: z.string().optional(),
      asset_directory: z.string().optional(),
      prefab_path: z.string().optional(),
    },
    outputSchema: output_schemas.compound_create,
    annotations: edit_tool,
  },
  async (args) => {
    const parts = [];
    const count = args.count ?? 6;
    const rows = args.rows ?? 5;
    const columns = args.columns ?? 12;
    const spacing = args.spacing ?? 0.004;
    const directory = (
      args.asset_directory ??
      "cache/mcp/blockout/meshes"
    ).replace(/[\\/]+$/g, "");
    const base_name = safe_asset_name(args.name);

    if (args.pattern === "keyboard_keys")
    {
      const key_size = args.size ?? [0.018, 0.008, 0.018];
      const total = Math.min(64, rows * columns);
      const mesh_path =
        `${directory}/${base_name}_key.mesh`;
      for (let index = 0; index < total; index++)
      {
        const row = Math.floor(index / columns);
        const column = index % columns;
        const row_columns = Math.min(
          columns,
          total - row * columns,
        );
        parts.push({
          name: `key_${row}_${column}`,
          shape: "rounded_box",
          mesh_path,
          reuse_existing: true,
          size: key_size,
          radius: Math.min(...key_size) * 0.18,
          segments: 2,
          position: [
            (
              column -
              (row_columns - 1) * 0.5 +
              row * 0.18
            ) * (key_size[0] + spacing),
            0,
            (
              row -
              (rows - 1) * 0.5
            ) * (key_size[2] + spacing),
          ],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "drawers")
    {
      const drawer_size = args.size ?? [0.5, 0.18, 0.025];
      const mesh_path =
        `${directory}/${base_name}_drawer.mesh`;
      const knob_path =
        `${directory}/${base_name}_knob.mesh`;
      for (let i = 0; i < Math.min(count, 24); i++)
      {
        const y = i * (drawer_size[1] + spacing);
        parts.push({
          name: `drawer_${i}`,
          shape: "inset_panel",
          mesh_path,
          reuse_existing: true,
          size: drawer_size,
          border: Math.min(
            drawer_size[0],
            drawer_size[1],
          ) * 0.08,
          inset: drawer_size[2] * 0.2,
          position: [0, y, 0],
          material: args.material,
        });
        parts.push({
          name: `drawer_knob_${i}`,
          shape: "rounded_cylinder",
          mesh_path: knob_path,
          reuse_existing: true,
          size: [0.025, 0.03, 0.025],
          radius: 0.0125,
          height: 0.03,
          bevel: 0.002,
          segments: 12,
          position: [0, y, drawer_size[2] * 0.8],
          rotation_euler: [90, 0, 0],
          material: args.accent_material ?? args.material,
        });
      }
    }
    else if (
      args.pattern === "slats" ||
      args.pattern === "wall_trim"
    )
    {
      const part_size = args.size ?? (
        args.pattern === "slats"
          ? [0.04, 1.0, 0.025]
          : [1.0, 0.08, 0.025]
      );
      const mesh_path =
        `${directory}/${base_name}_${args.pattern}.mesh`;
      for (let i = 0; i < count; i++)
      {
        parts.push({
          name: `${args.pattern}_${i}`,
          shape: "beveled_box",
          mesh_path,
          reuse_existing: true,
          size: part_size,
          bevel: Math.min(...part_size) * 0.12,
          position: args.pattern === "slats"
            ? [
                (
                  i -
                  (count - 1) * 0.5
                ) * (part_size[0] + spacing),
                0,
                0,
              ]
            : [
                (
                  i -
                  (count - 1) * 0.5
                ) * (part_size[0] + spacing),
                0,
                0,
              ],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "books")
    {
      for (let i = 0; i < count; i++)
      {
        const height = 0.18 + (i % 4) * 0.015;
        const width = 0.025 + (i % 3) * 0.006;
        parts.push({
          name: `book_${i}`,
          shape: "beveled_box",
          size: [width, height, 0.13],
          bevel: 0.002,
          position: [
            (
              i -
              (count - 1) * 0.5
            ) * (0.04 + spacing),
            height * 0.5,
            0,
          ],
          rotation_euler: [
            0,
            0,
            (i % 5 === 0 ? -4 : 0),
          ],
          material: i % 2 === 0
            ? args.material
            : args.accent_material ?? args.material,
        });
      }
    }
    else if (args.pattern === "buttons")
    {
      const button_size = args.size ?? [0.018, 0.008, 0.018];
      const total = Math.min(64, rows * columns);
      const mesh_path =
        `${directory}/${base_name}_button.mesh`;
      for (let i = 0; i < total; i++)
      {
        const row = Math.floor(i / columns);
        const column = i % columns;
        parts.push({
          name: `button_${row}_${column}`,
          shape: "rounded_cylinder",
          mesh_path,
          reuse_existing: true,
          size: button_size,
          radius: button_size[0] * 0.5,
          height: button_size[1],
          bevel: button_size[1] * 0.18,
          segments: 12,
          position: [
            (
              column -
              (columns - 1) * 0.5
            ) * (button_size[0] + spacing),
            0,
            (
              row -
              (rows - 1) * 0.5
            ) * (button_size[2] + spacing),
          ],
          material: args.material,
        });
      }
    }
    else if (args.pattern === "cable")
    {
      if (!args.path_points)
      {
        return tool_result(
          structured_error(
            "cable requires path_points",
            { code: "invalid_arguments" },
          ),
        );
      }
      parts.push({
        name: "cable",
        shape: "pipe",
        path_points: args.path_points,
        radius: (args.size ?? [0.012, 0.012, 0.012])[0] * 0.5,
        segments: 10,
        material: args.material,
      });
    }
    else if (args.pattern === "cushions")
    {
      const cushion_size = args.size ?? [0.45, 0.12, 0.45];
      const mesh_path =
        `${directory}/${base_name}_cushion.mesh`;
      for (let i = 0; i < count; i++)
      {
        parts.push({
          name: `cushion_${i}`,
          shape: "rounded_box",
          mesh_path,
          reuse_existing: true,
          size: cushion_size,
          radius: Math.min(...cushion_size) * 0.42,
          segments: 6,
          position: [
            (
              i -
              (count - 1) * 0.5
            ) * (cushion_size[0] + spacing),
            0,
            0,
          ],
          material: args.material,
        });
      }
    }

    if (parts.length === 0 || parts.length > 64)
    {
      return tool_result(
        structured_error(
          "detail pattern produced an invalid part count",
          { code: "invalid_arguments" },
        ),
      );
    }

    const compound_tool = tool_registry.get("compound_create");
    return compound_tool.handler({
      name: args.name,
      parent_id: args.parent_id,
      position: args.position,
      rotation_euler: args.rotation_euler,
      asset_directory: args.asset_directory,
      prefab_path: args.prefab_path,
      parts,
    });
  },
);

register_tool(
  server,
  "entity_update",
  "Rename, activate, deactivate, reparent, or retag an entity in edit mode. Use parent_id root to detach. tags_mode defaults to replace; use merge to preserve semantic identity. prefab_attributes \"key=value,key=value\" edits a prefab instance's stored attributes, code or file prefab (a car's paint_color_r/g/b, paint_preset, camera_follows, telemetry, drivable); they apply after world_save and the next world load.",
  {
    id: z.string(),
    name: z.string().optional(),
    active: z.boolean().optional(),
    transient: z.boolean().optional(),
    parent_id: z.string().optional(),
    tags: z.string().optional(),
    tags_mode: z.enum([
      "replace",
      "merge",
    ]).optional(),
    prefab_attributes: z.string().optional(),
  },
  "entity_update",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "entity_clone",
  "Clone an entity hierarchy in edit mode, optionally renaming, reparenting, and selecting the clone.",
  {
    id: z.string(),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    select: z.boolean().optional(),
  },
  "entity_clone",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "entity_move_index",
  "Move an entity to a sibling/root index in edit mode.",
  {
    id: z.string(),
    index: z.number().int().min(0),
  },
  "entity_move_index",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "viewport_frame",
  "Frame the complete render component hierarchy of the current selection or a specific entity. Fits every subtree AABB corner to the horizontal and vertical camera FOV with explicit padding.",
  {
    id: z.string().optional(),
    view: z.enum([
      "perspective",
      "front",
      "back",
      "left",
      "right",
      "top",
    ]).optional(),
    padding: z.number().min(1).max(4).optional(),
  },
  "viewport_frame",
  { annotations: edit_tool, outputSchema: output_schemas.camera_snapshot },
);

register_tool(
  server,
  "asset_viewer_open",
  "Show or hide the Asset Viewer without changing the main scene viewport.",
  {
    visible: z.boolean().optional(),
  },
  "asset_viewer_open",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_status",
  "Read the Asset Viewer selection, loaded preview, and orbit state.",
  {},
  "asset_viewer_status",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_select",
  "Select and load a catalog asset in the Asset Viewer without changing the main scene viewport.",
  {
    asset_id: z.string().optional(),
    id: z.string().optional(),
    name: z.string().optional(),
  },
  "asset_viewer_select",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_preview_entity",
  "Open the Asset Viewer and preview an isolated entity hierarchy without changing the main viewport.",
  {
    id: z.union([z.string(), z.number().int()]),
  },
  "asset_viewer_preview_entity",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_set_view",
  "Set the Asset Viewer orbit using a named view or explicit yaw, pitch, and zoom.",
  {
    view: z.enum([
      "perspective",
      "front",
      "back",
      "left",
      "right",
      "top",
      "bottom",
    ]).optional(),
    yaw: z.number().optional(),
    pitch: z.number().min(-1.45).max(1.45).optional(),
    zoom: z.number().min(0.2).max(8).optional(),
  },
  "asset_viewer_set_view",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_screenshot",
  "Save a screenshot of the current Asset Viewer preview without capturing or moving the main scene viewport. Captures default to a solid render against the sky regardless of the panel display; pass shading or backdrop to override either.",
  {
    path: z.string().optional(),
    width: z.number().int().min(256).max(2048).optional(),
    height: z.number().int().min(256).max(2048).optional(),
    shading: z.enum(["solid", "wire", "vertices"]).optional(),
    backdrop: z
      .enum(["auto", "sky", "charcoal", "slate", "paper"])
      .optional(),
  },
  "asset_viewer_screenshot",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

const tree_controls_schema = {
  species: z.string().optional().describe("species id from tree_species_list, e.g. olive, aleppo_pine"),
  reset: z.boolean().optional().describe("reset every control to the species defaults before applying the rest"),
  age: z.number().min(0).max(1).optional().describe("0 young sapling, 1 old veteran"),
  leafiness: z.number().min(0).max(1).optional().describe("0 sparse crown, 1 dense crown"),
  branchiness: z.number().min(0).max(1).optional().describe("0 few long limbs, 1 many short branches"),
  wildness: z.number().min(0).max(1).optional().describe("0 tidy and symmetric, 1 wind bent and irregular"),
  season: z.enum(["spring", "summer", "autumn", "winter"]).optional(),
  seed: z.number().int().min(0).optional(),
  quality: z.enum(["mobile", "standard", "hero"]).optional().describe("triangle budget tier"),
};

const tree_view_schema = {
  yaw: z.number().optional().describe("preview orbit yaw in degrees"),
  pitch: z.number().min(-83).max(83).optional().describe("preview orbit pitch in degrees, positive looks down"),
  zoom: z.number().min(0.2).max(8).optional().describe("1 frames the whole tree, larger moves closer"),
};

register_tool(
  server,
  "tree_creator_open",
  "Show or hide the Tree Creator window (procedural trees from regional species presets).",
  {
    visible: z.boolean().optional(),
  },
  "tree_creator_open",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "tree_species_list",
  "List Tree Creator presets by region. For detailed summer trees look for summer_scanned_shoots and a bark_height_map. Pass reload to re-read project presets.",
  {
    region: z.string().optional().describe("filter by region name, e.g. Greece"),
    reload: z.boolean().optional(),
  },
  "tree_species_list",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "tree_generate",
  "Generate a tree in the Tree Creator preview from a species preset and the simple controls (age, leafiness, branchiness, wildness, season, seed, quality). Unnamed controls keep their current values. Returns triangle and vertex counts, height and crown width.",
  {
    ...tree_controls_schema,
    ...tree_view_schema,
  },
  "tree_generate",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_local_tool("tree_preview_capture", {
  title: "tree preview capture",
  description: "Render the Tree Creator preview to a PNG (inside cache/mcp/library/thumbnails/) and return it as image content. Optional yaw, pitch (degrees), and zoom change the preview view first.",
  inputSchema: {
    path: z.string().optional().describe("png file name"),
    width: z.number().int().min(128).max(2048).optional(),
    height: z.number().int().min(128).max(2048).optional(),
    wait_ms: z.number().int().min(0).max(20000).optional(),
    ...tree_view_schema,
  },
  outputSchema: output_schemas.generic,
  annotations: edit_tool,
}, async (args) => {
  const { wait_ms, ...command_args } = args;
  const request_started_ms = Date.now();
  const result = await send_engine_command("tree_preview_capture", command_args);
  if (!result.ok || !result.path)
  {
    return tool_result(result);
  }

  const file_path = path.isAbsolute(result.path) ? result.path : path.join(project_root, result.path);
  const deadline = Date.now() + (wait_ms ?? 8000);
  let image_buffer = null;
  while (Date.now() <= deadline)
  {
    try
    {
      const stat = await fs.stat(file_path);
      if (stat.mtimeMs >= request_started_ms - 5 && stat.size > 0)
      {
        // the engine writes the file in one go, a second stat confirms it stopped growing
        await new Promise((resolve) => setTimeout(resolve, 100));
        const settled = await fs.stat(file_path);
        if (settled.size === stat.size)
        {
          image_buffer = await fs.readFile(file_path);
          break;
        }
      }
    }
    catch
    {
    }
    await new Promise((resolve) => setTimeout(resolve, 100));
  }

  const normalized = normalize_result({ ...result, ready: Boolean(image_buffer) });
  const content = [{ type: "text", text: JSON.stringify(normalized) }];
  if (image_buffer)
  {
    content.push({ type: "image", mimeType: "image/png", data: image_buffer.toString("base64") });
  }
  return { structuredContent: normalized, content, isError: false };
});

register_tool(
  server,
  "tree_export",
  "Generate a tree (same controls as tree_generate) and export it to models/trees/<name>/ as a .prefab with a .mesh (streamable virtual geometry), bark and foliage materials, textures and a trunk capsule collider. variations exports several seeds at once. Load the result with prefab_load or scatter it by prefab path.",
  {
    ...tree_controls_schema,
    name: z.string().optional().describe("folder and file name, defaults to <species>_<seed>"),
    variations: z.number().int().min(1).max(16).optional().describe("export this many consecutive seeds"),
  },
  "tree_export",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "tree_species_save",
  "Save a new tree recipe and reload the presets. Supply a complete species JSON or use base_species with an existing preset id, a new id and overrides. Inherited geometry settings, UV frames and scan maps are saved into the new recipe.",
  {
    json: z.string().describe("Species JSON, e.g. " + JSON.stringify({base_species: "olive", id: "low_olive", height: 3.6, trunk: {radius: 0.075}})),
  },
  "tree_species_save",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_refresh",
  "Refresh the Asset Viewer catalog and disk-only asset index.",
  {},
  "asset_viewer_refresh",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_list",
  "List Asset Viewer catalog and disk-only assets with optional filtering, sorting, and pagination.",
  {
    query: z.string().optional(),
    type: z
      .enum(["all", "mesh", "material", "prefab", "texture"])
      .optional(),
    sort: z.enum(["name", "quality", "type"]).optional(),
    offset: z.number().int().min(0).optional(),
    limit: z.number().int().min(1).max(500).optional(),
    include_disk_only: z.boolean().optional(),
  },
  "asset_viewer_list",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_inspect",
  "Inspect an Asset Viewer catalog asset, dependencies, and technical data.",
  {
    asset_id: z.string(),
  },
  "asset_viewer_inspect",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_set_selection",
  "Replace or modify the Asset Viewer multi-selection and optionally focus one selected asset.",
  {
    asset_ids: z.array(z.string()),
    mode: z.enum(["replace", "add", "remove", "toggle"]),
    focus_asset_id: z.string().optional(),
  },
  "asset_viewer_set_selection",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_set_display",
  "Set Asset Viewer shading, backdrop, statistics, turntable and framing options.",
  {
    shading: z.enum(["solid", "wire", "vertices"]).optional(),
    backdrop: z
      .enum(["auto", "sky", "charcoal", "slate", "paper"])
      .optional(),
    show_stats: z.boolean().optional(),
    auto_rotate: z.boolean().optional(),
    frame: z.boolean().optional(),
    reset_camera: z.boolean().optional(),
  },
  "asset_viewer_set_display",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_preview_path",
  "Preview a linked asset file by path in the Asset Viewer.",
  {
    path: z.string(),
  },
  "asset_viewer_preview_path",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_reload",
  "Reload the selected catalog asset or linked file preview from disk.",
  {},
  "asset_viewer_reload",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_mesh",
  "Edit the loaded mesh in memory by simplifying, optimizing, reverting, or changing options.",
  {
    action: z.enum([
      "simplify",
      "optimize",
      "revert",
      "set_options",
    ]),
    target_ratio: z.number().min(0.01).max(1).optional(),
    confirm: z.boolean().optional(),
  },
  "asset_viewer_mesh",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_mesh_save",
  "Overwrite the loaded mesh file with the current Asset Viewer mesh edits.",
  {
    confirm: z.boolean(),
  },
  "asset_viewer_mesh_save",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_rename",
  "Rename one Asset Viewer catalog asset or linked file.",
  {
    asset_id: z.string().optional(),
    path: z.string().optional(),
    new_name: z.string(),
  },
  "asset_viewer_rename",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_delete",
  "Permanently delete Asset Viewer catalog assets or one linked file. Prefabs include their owned dependency copies and always require confirm true.",
  {
    asset_ids: z.array(z.string()).optional(),
    path: z.string().optional(),
    confirm: z.boolean(),
  },
  "asset_viewer_delete",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_cleanup_scan",
  "Scan the Asset Viewer library for orphaned files without deleting anything.",
  {},
  "asset_viewer_cleanup_scan",
  { annotations: read_only, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "asset_viewer_cleanup_apply",
  "Delete the orphan files in the latest Asset Viewer cleanup scan.",
  {
    confirm: z.boolean(),
    generation: z.number().int().min(1),
  },
  "asset_viewer_cleanup_apply",
  { annotations: destructive_tool, outputSchema: output_schemas.generic },
);

register_tool(
  server,
  "entity_delete",
  "Delete an entity in edit mode.",
  {
    id: z.string(),
  },
  "entity_delete",
  { annotations: destructive_tool, outputSchema: output_schemas.delete_receipt },
);

register_tool(
  server,
  "entity_delete_children",
  "Delete all direct children of an entity immediately in edit mode and return any remaining direct children.",
  {
    id: z.string(),
  },
  "entity_delete_children",
  { annotations: destructive_tool, outputSchema: output_schemas.delete_receipt },
);

register_tool(
  server,
  "entity_select",
  "Select an entity by id in edit mode.",
  {
    id: z.string(),
  },
  "entity_select",
  { annotations: edit_tool, outputSchema: output_schemas.selection_get },
);

register_tool(
  server,
  "entity_set_transform",
  "Set an entity transform in edit mode, parent-local by default or in world space with space world.",
  transform_set_args,
  "entity_set_transform",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_local_tool(
  "entity_set_transform_batch",
  {
    title: "entity set transform batch",
    description: "Set many entity transforms in edit mode through one native engine batch command, parent-local by default or world per item with space world.",
    inputSchema: {
      items: z.array(z.object(transform_set_args)).min(1).max(64),
    },
    outputSchema: output_schemas.transform_batch_receipt,
    annotations: edit_tool,
  },
  async ({ items }) => {
    const args = { count: items.length };
    const keys = Object.keys(transform_set_args);
    for (let i = 0; i < items.length; i++) {
      for (const key of keys) {
        if (items[i][key] !== undefined && items[i][key] !== null) {
          args[`item_${i}_${key}`] = items[i][key];
        }
      }
    }

    const result = await send_engine_command("entity_set_transform_batch", args);
    return tool_result({
      ...result,
      updated_count: result.updated_count ?? result.updated?.length ?? 0,
    });
  },
);

register_tool(
  server,
  "entity_add_component",
  "Add a component to an entity in edit mode.",
  {
    id: z.string(),
    type: component_type,
  },
  "entity_add_component",
  { annotations: edit_tool, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "entity_remove_component",
  "Remove a component from an entity in edit mode.",
  {
    id: z.string(),
    type: component_type,
  },
  "entity_remove_component",
  { annotations: destructive_tool, outputSchema: output_schemas.entity },
);

register_tool(
  server,
  "entity_render_materials",
  "Read render material names for an entity and optionally its descendants. Use before destructive rebuilds that must preserve materials.",
  {
    id: z.string(),
    include_descendants: z.boolean().optional(),
  },
  "entity_render_materials",
  { annotations: read_only, outputSchema: output_schemas.entity_render_materials },
);

register_tool(
  server,
  "resource_list",
  "List cached engine resources by type, including names, paths, states, and flags.",
  {
    type: resource_type.optional(),
    limit: z.number().int().min(1).max(5000).optional(),
    offset: z.number().int().min(0).optional(),
  },
  "resource_list",
  { annotations: read_only, outputSchema: output_schemas.resource_list },
);

register_tool(
  server,
  "resource_load",
  "Load a resource into the cache by type and path.",
  {
    type: z.enum(["texture", "material", "mesh", "animation"]),
    path: z.string(),
    flags: z.number().int().min(0).optional(),
  },
  "resource_load",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  server,
  "resource_reload",
  "Reload a cached resource by name or path.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
  },
  "resource_reload",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  server,
  "resource_save",
  "Save a cached resource to its current path or a new save_path.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
    save_path: z.string().optional(),
  },
  "resource_save",
  { annotations: edit_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  server,
  "resource_remove",
  "Remove a cached resource by name or path. Set delete_file to also delete files inside cache/mcp/blockout.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    type: resource_type.optional(),
    delete_file: z.boolean().optional(),
  },
  "resource_remove",
  { annotations: destructive_tool, outputSchema: output_schemas.resource_receipt },
);

register_tool(
  server,
  "material_get",
  "Inspect one cached material by name or path, including all scalar properties and texture slots.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
  },
  "material_get",
  { annotations: read_only, outputSchema: output_schemas.material },
);

register_tool(
  server,
  "material_create",
  "Create, save, and cache a new material file in edit mode.",
  {
    path: z.string(),
    name: z.string().optional(),
  },
  "material_create",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  server,
  "material_set_property",
  "Set one scalar material property in edit mode. Use material_get to inspect valid property names. Glass uses color_a, ior, absorption, and thickness; transmission and transparency are accepted as inverted color_a.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    property: z.string(),
    value: z.number(),
  },
  "material_set_property",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

const texture_layer_schema = z.object({
  type: z.enum([
    "fill",
    "linear_gradient",
    "radial_gradient",
    "noise",
    "checker",
    "stripes",
    "bricks",
    "tiles",
    "spots",
    "scratches",
    "shape",
    "text",
  ]),
  blend: z.enum([
    "normal",
    "multiply",
    "screen",
    "overlay",
    "add",
    "subtract",
    "difference",
    "darken",
    "lighten",
  ]).optional(),
  color: z.union([z.string(), vector4]).optional(),
  color_b: z.union([z.string(), vector4]).optional(),
  opacity: z.number().min(0).max(1).optional(),
  value_as_alpha: z.boolean().optional(),
  invert: z.boolean().optional(),
  scale_x: z.number().optional(),
  scale_y: z.number().optional(),
  offset_x: z.number().optional(),
  offset_y: z.number().optional(),
  rotation: z.number().optional(),
  noise: z.enum([
    "value",
    "perlin",
    "ridged",
    "worley",
  ]).optional(),
  frequency: z.number().min(0.25).max(256).optional(),
  octaves: z.number().int().min(1).max(8).optional(),
  lacunarity: z.number().min(1.05).max(4).optional(),
  gain: z.number().min(0.05).max(0.95).optional(),
  warp: z.number().min(0).max(1).optional(),
  contrast: z.number().min(0.01).max(8).optional(),
  brightness: z.number().min(-1).max(1).optional(),
  count_x: z.number().min(1).max(256).optional(),
  count_y: z.number().min(1).max(256).optional(),
  mortar: z.number().min(0).max(0.45).optional(),
  row_offset: z.number().min(0).max(1).optional(),
  variation: z.number().min(0).max(1).optional(),
  angle: z.number().optional(),
  duty: z.number().min(0.02).max(0.98).optional(),
  density: z.number().min(0.01).max(1).optional(),
  sharpness: z.number().min(0.05).max(8).optional(),
  shape: z.enum([
    "rectangle",
    "rounded_rectangle",
    "ellipse",
    "polygon",
    "line",
  ]).optional(),
  x: z.number().optional(),
  y: z.number().optional(),
  width: z.number().optional(),
  height: z.number().optional(),
  corner: z.number().optional(),
  thickness: z.number().optional(),
  points: z.array(z.number()).optional(),
  text: z.string().optional(),
  font: z.string().optional(),
  font_size: z.number().min(0.01).max(1).optional(),
  letter_spacing: z.number().optional(),
  line_spacing: z.number().optional(),
  align: z.enum(["left", "center", "right"]).optional(),
  relief: z.number().min(-1).max(1).optional(),
  roughness: z.number().min(0).max(1).optional(),
  roughness_b: z.number().min(0).max(1).optional(),
  metalness: z.number().min(0).max(1).optional(),
  occlusion: z.number().min(0).max(1).optional(),
  clip_low: z.number().min(0).max(1).optional(),
  clip_high: z.number().min(0).max(1).optional(),
});

const texture_generate_args = {
  name: z.string().optional(),
  path: z.string().optional(),
  layers: z.array(texture_layer_schema).min(1).max(24),
  width: z.number().int().min(32).max(2048).optional(),
  height: z.number().int().min(32).max(2048).optional(),
  seed: z.number().int().min(0).optional(),
  seamless: z.boolean().optional(),
  normal_strength: z.number().min(0).max(8).optional(),
  normal_bevel: z.number().min(0).max(16).optional(),
  base_roughness: z.number().min(0).max(1).optional(),
  base_metalness: z.number().min(0).max(1).optional(),
  library_asset: z.boolean().optional(),
  material_path: z.string().optional(),
};

register_tool(
  server,
  "texture_generate",
  [
    "Composite a texture from procedural layers and always write color and roughness maps, plus normal and packed maps when layers carry relief, varying roughness, metalness or occlusion.",
    "Layers stack bottom to top. Use fill and noise for surfaces, bricks, tiles, stripes and checker for repeating structure, spots and scratches for wear, shape and text for labels and decals.",
    "Colors accept #rrggbb, #rrggbbaa, or rgba arrays in either zero to one or zero to 255 range. Give a layer color and color_b to tint it by its pattern value.",
    "Set relief for bumps, roughness and roughness_b for surface finish, and metalness for metal. Pass material_path to attach every generated map to that material.",
    "For cloth, paper, leather and other continuous surfaces, relief must come from smooth noise. Never put relief on checker, tiles, bricks or stripes unless visible seams or grooves are explicitly required, because their periodic boundaries become grooves in the normal map. Hard relief edges are softened over normal_bevel texels (at 512, default 3) so a groove lights as a bevel rather than a hairline, pass 0 for razor edges.",
    "The response reports mean color, contrast and seam_error so a tiling texture can be tuned without looking at it.",
  ].join(" "),
  texture_generate_args,
  "texture_generate",
  { annotations: edit_tool, outputSchema: output_schemas.generic },
);

register_local_tool(
  "material_textured_create",
  {
    description: [
      "Create a material and generate its textures in one call, attaching color, roughness, normal and packed maps.",
      "roughness and metalness are baked into the maps (the material scalars stay 1 and multiply the maps).",
      "clearcoat, clearcoat_roughness, ior, sheen and tiling are applied to the material after the maps are attached, so a glaze or varnish keeps its highlight.",
      "Also supports glass absorption/thickness, emission, anisotropy rotation, flakes/pearl/coat tint and texture transforms. height is texture pixels; displacement_height controls material displacement.",
      "Returns the resolved material_path, use that path for every later material call.",
    ].join(" "),
    inputSchema: {
      ...texture_generate_args,
      ...Object.fromEntries([...textured_material_scalar_keys]
        .filter((key) => key !== "height")
        .map((key) => [key, z.number().optional()])),
      displacement_height: z.number().min(0).optional().describe("material displacement multiplier; height is texture pixel height"),
      color: vector4.optional().describe("linear RGBA albedo multipliers"),
      base_color: vector4.optional(),
      name: z.string(),
      material_path: z.string().optional(),
      texture_name: z.string().optional(),
      texture_path: z.string().optional(),
      tiling: z.number().min(0.1).max(100).optional(),
      roughness: z.number().min(0).max(1).optional(),
      metalness: z.number().min(0).max(1).optional(),
      color_r: z.number().min(0).max(1).optional(),
      color_g: z.number().min(0).max(1).optional(),
      color_b: z.number().min(0).max(1).optional(),
      color_a: z.number().min(0).max(1).optional(),
      clearcoat: z.number().min(0).max(1).optional(),
      clearcoat_roughness: z.number().min(0).max(1).optional(),
      ior: z.number().min(1).max(3).optional(),
      sheen: z.number().min(0).max(1).optional(),
      anisotropic: z.number().min(0).max(1).optional(),
      subsurface_scattering: z.number().min(0).max(1).optional(),
      subsurface_radius: z.number().min(0).max(0.05).optional().describe("meters light travels under the surface, skin is about 0.0015, 0 keeps the cheap wrapped diffuse"),
      subsurface_color_r: z.number().min(0).max(1).optional().describe("red travel distance as a fraction of subsurface_radius, skin is 1, 0.35, 0.18"),
      subsurface_color_g: z.number().min(0).max(1).optional(),
      subsurface_color_b: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async (args) => {
    const material = await send_engine_command(
      "material_create",
      {
        path: args.material_path ?? material_file_name(args.name),
        name: args.name,
      },
    );
    if (!material.ok)
    {
      return tool_result(material);
    }

    // the engine resolves a bare file name into the mcp materials folder and reports the full
    // path under material.resource.path, the bare name is not addressable afterwards
    const material_path =
      material.material?.resource?.path ??
      material.resource?.path ??
      material.material?.path ??
      args.material_path ??
      material_file_name(args.name);
    const texture = await send_engine_command(
      "texture_generate",
      {
        name: args.texture_name ?? args.name,
        path: args.texture_path,
        layers: args.layers,
        width: args.width,
        height: args.height,
        seed: args.seed,
        seamless: args.seamless,
        normal_strength: args.normal_strength,
        normal_bevel: args.normal_bevel,
        base_roughness:
          args.base_roughness ??
          args.roughness,
        base_metalness:
          args.base_metalness ??
          args.metalness,
        library_asset: args.library_asset,
        material_path,
      },
    );
    if (!texture.ok)
    {
      return tool_result({
        ok: false,
        error: texture.error ?? "texture generation failed",
        material_path,
        texture,
      });
    }

    // scalars go on after the maps, attaching a map rewrites its multiplier and only material
    // properties may reach material_set_property, generation arguments are not
    const scalars = textured_material_scalars(args);
    const applied = [];
    for (const [property, value] of Object.entries(scalars))
    {
      const result = await send_engine_command(
        "material_set_property",
        {
          path: material_path,
          property,
          value,
        },
      );
      if (!result.ok)
      {
        return tool_result({
          ok: false,
          error: `${property}: ${result.error ?? "material property failed"}`,
          material_path,
          texture,
          applied_properties: applied,
        });
      }
      applied.push(property);
    }

    return tool_result({
      ok: true,
      material_path,
      texture,
      applied_properties: applied,
    });
  },
);

register_tool(
  server,
  "material_set_texture",
  "Set one material texture slot in edit mode by texture type, path, and optional slot.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    texture_type: material_texture_type,
    texture_path: z.string(),
    slot: z.number().int().min(0).max(3).optional(),
  },
  "material_set_texture",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  server,
  "material_apply_preset",
  "Apply a complete engine paint or surface preset to a cached material. Paint presets accept a linear RGBA color.",
  {
    name: z.string().optional(),
    path: z.string().optional(),
    kind: z.enum(["paint", "surface"]),
    preset: z.enum([
      "gloss_solid",
      "metallic",
      "satin",
      "matte",
      "pearl",
      "candy",
      "chameleon",
      "glass_clear",
      "glass_tinted",
      "headlight_lens",
      "taillight_lens",
      "rubber",
      "carbon_fiber",
      "chrome",
      "polished_metal",
      "brake_disc",
      "leather",
      "black_plastic",
      "emissive_red",
      "emissive_white",
    ]),
    color: vector4.optional(),
  },
  "material_apply_preset",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_tool(
  server,
  "material_semantic_create",
  "Create or update one reusable semantic material. Colors are linear RGBA. Prefer material_palette_create for a coordinated room palette.",
  {
    path: z.string(),
    semantic: semantic_material,
    color: vector4.optional(),
  },
  "material_semantic_create",
  { annotations: edit_tool, outputSchema: output_schemas.material },
);

register_local_tool(
  "material_palette_create",
  {
    title: "material palette create",
    description: "Create a coordinated reusable material palette for a generated scene. Returns material names and paths ready for compound_create parts.",
    inputSchema: {
      theme: z.enum([
        "cozy",
        "neutral",
        "cool",
        "vibrant",
        "industrial",
        "retail",
        "aviation",
      ]).optional(),
      directory: z.string().optional(),
      prefix: z.string().optional(),
      semantics: z.array(semantic_material).min(1).max(17).optional(),
      accent_ratio: z.number().min(0.05).max(0.35).optional(),
      texture_scale: z.number().min(0.1).max(100).optional(),
      roughness_bias: z.number().min(-0.5).max(0.5).optional(),
      wear: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: edit_tool,
  },
  async ({
    theme = "cozy",
    directory = "cache/mcp/blockout/materials",
    prefix = "palette",
    accent_ratio = 0.12,
    texture_scale = 1,
    roughness_bias = 0,
    wear = 0,
    semantics = [
      "painted_wall",
      "wood",
      "black_plastic",
      "fabric",
      "metal",
      "glass",
      "screen",
      "screen_on",
      "emissive",
      "concrete",
      "painted_metal",
    ],
  }) => {
    const palette = [];
    const base_directory = directory.replace(/[\\/]+$/g, "");
    for (const semantic of semantics)
    {
      const srgb = palette_themes[theme][semantic];
      const result = await send_engine_command(
        "material_semantic_create",
        {
          path: `${base_directory}/${safe_asset_name(prefix)}_${semantic}.xml`,
          semantic,
          color: srgb ? srgb_to_linear(srgb) : undefined,
        },
      );
      if (!result.ok)
      {
        return tool_result({
          ...result,
          palette,
          failed_semantic: semantic,
        });
      }
      palette.push({
        semantic,
        material: result.material,
      });
      const finish = semantic_finish_rules[semantic] ?? {};
      const properties = {
        ...finish,
        roughness: finish.roughness === undefined
          ? undefined
          : Math.max(
            0,
            Math.min(
              1,
              finish.roughness + roughness_bias,
            ),
          ),
        texture_tiling_x: texture_scale,
        texture_tiling_y: texture_scale,
        color_variation_from_instance:
          wear * 0.08,
      };
      for (const [property, value] of Object.entries(properties))
      {
        if (value === undefined)
        {
          continue;
        }
        const configured = await send_engine_command(
          "material_set_property",
          {
            path:
              `${base_directory}/${safe_asset_name(prefix)}_${semantic}.xml`,
            property,
            value,
          },
        );
        if (!configured.ok)
        {
          return tool_result({
            ...configured,
            palette,
            failed_semantic: semantic,
            failed_property: property,
          });
        }
      }
    }

    return tool_result({
      ok: true,
      theme,
      palette,
      count: palette.length,
      art_direction: {
        accent_ratio,
        texture_scale,
        roughness_bias,
        wear,
      },
    });
  },
);

register_tool(
  server,
  "prefab_types",
  "List registered code prefab type names.",
  {},
  "prefab_types",
  { annotations: read_only, outputSchema: output_schemas.prefab_types },
);

register_tool(
  server,
  "prefab_save",
  "Save an entity hierarchy under cache/mcp/blockout/prefabs in edit mode.",
  {
    id: z.string(),
    path: z.string(),
  },
  "prefab_save",
  { annotations: edit_tool, outputSchema: output_schemas.prefab_receipt },
);

register_tool(
  server,
  "entity_make_game_ready",
  "Bake every part under an entity that shares a material into one mesh, leaving one render entity per material. Runs automatically when a focused asset is saved, so call it directly only for an entity that represents a single object and was not built through the focused asset flow. Reports what merged and what it left alone, with the reason.",
  {
    id: z.string(),
    path: z.string().optional(),
  },
  "entity_make_game_ready",
  { annotations: edit_tool },
);

register_tool(
  server,
  "prefab_load",
  "Load a .prefab file into an existing parent entity or a new root entity in edit mode.",
  {
    path: z.string(),
    parent_id: z.string().optional(),
    name: z.string().optional(),
  },
  "prefab_load",
  { annotations: edit_tool, outputSchema: output_schemas.prefab_receipt },
);

register_tool(
  server,
  "component_get",
  "Read editable properties and registered raw members for a component on an entity.",
  {
    id: z.string(),
    type: component_type,
  },
  "component_get",
  { annotations: read_only, outputSchema: output_schemas.component_get },
);

register_tool(
  server,
  "component_set",
  "Set one component property or registered raw member on an entity. Vector, color, bounding box, quaternion, and matrix values are arrays.",
  {
    id: z.string(),
    type: component_type,
    property: z.string(),
    value: component_value,
  },
  "component_set",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.component_set,
  },
);

register_tool(
  server,
  "component_set_batch",
  "Set many component properties or registered raw members on one entity component in a single engine command.",
  {
    id: z.string(),
    type: component_type,
    items: z.array(z.object({
      property: z.string(),
      value: component_value,
    })).min(1).max(128),
  },
  "component_set_batch",
  {
    annotations: edit_tool,
    outputSchema: output_schemas.component_set_batch,
    map_args: (args) => {
      const mapped = {
        id: args.id,
        type: args.type,
        count: args.items.length,
      };
      for (let i = 0; i < args.items.length; i++)
      {
        mapped[`property_${i}`] = args.items[i].property;
        mapped[`value_${i}`] = args.items[i].value;
      }
      return mapped;
    },
  },
);

register_tool(
  server,
  "component_action",
  [
    "Invoke deterministic component methods that are not simple property writes.",
    "Supported actions include terrain generate; spline generate_road_mesh, clear_road_mesh, spawn_instances, clear_instances, resample_control_points (value = spacing meters, default 40), simplify_control_points (value = tolerance meters, default 2); particle_system apply_preset and trigger_burst; physics apply_force and vehicle utility actions; audio_source play and stop; light fit_to_mesh; camera focus_selected. Camera focus_selected is for one render component, not hierarchy visual review; use viewport_frame for scenes.",
  ].join(" "),
  {
    id: z.string(),
    type: component_type,
    action: z.enum([
      "generate",
      "generate_road_mesh",
      "clear_road_mesh",
      "spawn_instances",
      "clear_instances",
      "resample_control_points",
      "simplify_control_points",
      "apply_preset",
      "trigger_burst",
      "apply_force",
      "sync_wheel_offsets",
      "reset_tire_wear",
      "shift_up",
      "shift_down",
      "shift_to_neutral",
      "draw_debug_visualization",
      "play",
      "stop",
      "fit_to_mesh",
      "focus_selected",
    ]),
    preset: z.string().optional(),
    value: z.union([z.string(), z.number()]).optional(),
    count: z.number().optional(),
    force: vector3.optional(),
    mode: z.enum(["constant", "force", "impulse"]).optional(),
  },
  "component_action",
  { annotations: edit_tool, outputSchema: output_schemas.component_action },
);

register_tool(
  server,
  "renderer_debug_get",
  "Read friendly renderer debug overlay and visualization options.",
  {},
  "renderer_debug_get",
  { annotations: read_only, outputSchema: output_schemas.renderer_debug },
);

register_tool(
  server,
  "renderer_debug_set",
  "Set a friendly renderer debug overlay or visualization option.",
  {
    option: z.enum(["aabb", "volumes", "picking_ray", "grid", "transform_handle", "selection_outline", "entity_icons", "text_3d", "performance_metrics", "physics", "wireframe", "meshlet_visualize", "cluster_visualize"]),
    value: z.union([z.boolean(), z.number(), z.string()]),
  },
  "renderer_debug_set",
  { annotations: edit_tool, outputSchema: output_schemas.renderer_debug },
);

register_tool(
  server,
  "physics_state",
  "Inspect rigid body and vehicle physics state for one entity.",
  {
    id: z.string(),
  },
  "physics_state",
  { annotations: read_only, outputSchema: output_schemas.physics_state },
);

register_tool(
  server,
  "vehicle_list",
  "List drivable cars in the world with occupancy, mcp control flag, view, position, and speed.",
  {},
  "vehicle_list",
  { annotations: read_only },
);

register_tool(
  server,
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
  server,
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
  server,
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
  server,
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
  server,
  "vehicle_exit",
  "Exit the occupied car in play mode when slow enough (same as E). Clears mcp pedal ownership.",
  {
    id: z.string().optional(),
  },
  "vehicle_exit",
  { annotations: edit_tool },
);

register_tool(
  server,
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
  server,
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
  server,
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
  server,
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
  server,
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
  server,
  "vehicle_reset",
  "Reset the car to its spawn pose and clear pedals with handbrake on. The in-game R key repairs the car in place.",
  {
    id: z.string().optional(),
  },
  "vehicle_reset",
  { annotations: edit_tool },
);

register_tool(
  server,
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
  server,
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
  server,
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
  server,
  "vehicle_export_hull",
  "Export the selected car's cooked chassis hull vertices to car_validation_hulls.csv for repeatable headless physics validation.",
  { id: z.string().optional() },
  "vehicle_export_hull",
  { annotations: edit_tool },
);

register_tool(
  server,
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
  server,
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

register_tool(
  server,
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
    map_args: (args) => {
      const code = args.code ?? args.script;
      if (code === undefined) {
        throw new Error("missing code");
      }
      return { code };
    },
  },
);

register_tool(
  server,
  "window_restore",
  "Restore the engine window when it is minimized. A minimized window stops rendering, so screenshots, GPU timings and frame-based waits stall; engine_status reports minimized. The user may minimize an instance on purpose, so only restore one you are working in. Does nothing for headless instances.",
  {},
  "window_restore",
  { annotations: edit_tool },
);

const agent_toolkit = register_agent_toolkit({
  register_local_tool,
  tool_registry,
  send_engine_command,
  tool_result,
  structured_error,
  normalize_result,
  read_only,
  edit_tool,
  read_only_mode,
  project_root,
  current_engine,
  engine_host,
  find_engine_executable,
  wait_for_bridge,
  headless_running: () => Boolean(headless && headless.child.exitCode === null),
  shader_reload_status: () => shader_reload_status(current_engine().port),
});

function register_text_resource(name, uri, title, description, read_text, mime_type = "text/markdown") {
  const resource = {
    name,
    uri,
    title,
    description,
    mimeType: mime_type,
  };
  resource_registry.set(name, resource);

  if (typeof server.registerResource === "function") {
    server.registerResource(name, uri, {
      title,
      description,
      mimeType: mime_type,
    }, async (resource_uri) => {
      const text = await read_text();
      return {
        contents: [
          {
            uri: resource_uri.href ?? uri,
            mimeType: mime_type,
            text,
          },
        ],
      };
    });
  }
}

register_text_resource(
  "engine_overview",
  "spartan://engine/overview",
  "Spartan Engine MCP Overview",
  "Architecture and usage notes for the Spartan MCP bridge.",
  () => engine_overview,
);

register_text_resource(
  "edit_rules",
  "spartan://engine/edit-rules",
  "Spartan MCP Edit Rules",
  "Safety and edit-mode rules for Spartan MCP tools.",
  () => edit_rules,
);

register_text_resource(
  "component_schemas",
  "spartan://engine/component-schemas",
  "Spartan Component Schemas",
  "Editable component property names and notes.",
  () => component_schema_markdown(),
);

register_text_resource(
  "parametric_modeling",
  "spartan://engine/parametric-modeling",
  "Spartan Parametric Modeling",
  "Shape selection, dimensions, budgets, and furniture patterns for procedural modeling.",
  () => parametric_modeling_guide,
);

register_text_resource(
  "scene_planning",
  "spartan://engine/scene-planning",
  "Spartan Generic Scene Planning",
  "Environment-agnostic semantic planning, scale, placement, lighting, and correction workflow.",
  () => scene_planning_guide,
);

register_text_resource(
  "construction_grammars",
  "spartan://engine/construction-grammars",
  "Spartan Construction Grammars",
  "Generic medium-scale assemblies for openings, roofs, circulation, structure, panels, supports, signs, cables, and facades.",
  () => construction_grammar_guide,
);

register_text_resource(
  "world_current",
  "spartan://world/current",
  "Current Spartan World",
  "Live world summary from the engine bridge.",
  async () => JSON.stringify(await send_engine_command("world_summary"), null, 2),
  "application/json",
);

register_text_resource(
  "console_recent",
  "spartan://console/recent",
  "Recent Spartan Console",
  "Recent engine console output.",
  async () => JSON.stringify(await send_engine_command("console_read", { limit: 80 }), null, 2),
  "application/json",
);

register_text_resource(
  "source_access",
  "spartan://source",
  "Spartan Source Access",
  "Use search_codebase and read_source_file for project-relative source files under source/ and tools/mcp/spartan_engine/.",
  () => [
    "# Spartan Source Access",
    "",
    "Use search_codebase to locate files and read_source_file to read focused line ranges.",
    "The source reader accepts project-relative paths under source/ and tools/mcp/spartan_engine/.",
  ].join("\n"),
);

register_text_resource(
  "advice_to_maintainers",
  "spartan://agent/advice-to-maintainers",
  "Spartan Advice To Maintainers",
  "Engine and MCP bugs and UX improvements that agents have asked the maintainers to fix.",
  () => read_advice(),
);

register_text_resource(
  "debug_log",
  "spartan://agent/debug-log",
  "Spartan MCP Debug Log",
  "Recent assistant prompts and engine command inputs/outputs for debugging MCP behavior.",
  () => read_debug_log(120),
  "application/jsonl",
);

function raw_shape_to_json_schema(shape) {
  return json_schema_from_raw_shape(shape);
}

function http_tool_list() {
  return [...tool_registry.values()].map((tool) => {
    const entry = {
      name: tool.name,
      title: tool.title,
      description: tool.description,
      inputSchema: raw_shape_to_json_schema(tool.inputSchema),
    };
    if (tool.outputSchema) {
      entry.outputSchema = raw_shape_to_json_schema(tool.outputSchema);
    }
    if (tool.annotations) {
      entry.annotations = tool.annotations;
    }
    return entry;
  });
}

function http_resource_list() {
  return [...resource_registry.values()].map((resource) => ({
    uri: resource.uri,
    name: resource.name,
    title: resource.title,
    description: resource.description,
    mimeType: resource.mimeType,
  }));
}

function http_resource_templates() {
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

async function read_resource(uri) {
  const resource = [...resource_registry.values()].find((entry) => entry.uri === uri);
  if (!resource) {
    return null;
  }

  if (uri === "spartan://world/current") {
    return JSON.stringify(await send_engine_command("world_summary"), null, 2);
  }
  if (uri === "spartan://console/recent") {
    return JSON.stringify(await send_engine_command("console_read", { limit: 80 }), null, 2);
  }
  if (uri === "spartan://engine/overview") {
    return engine_overview;
  }
  if (uri === "spartan://engine/edit-rules") {
    return edit_rules;
  }
  if (uri === "spartan://engine/component-schemas") {
    return component_schema_markdown();
  }
  if (uri === "spartan://engine/parametric-modeling") {
    return parametric_modeling_guide;
  }
  if (uri === "spartan://engine/scene-planning") {
    return scene_planning_guide;
  }
  if (uri === "spartan://engine/construction-grammars") {
    return construction_grammar_guide;
  }
  if (uri === "spartan://source") {
    return [
      "# Spartan Source Access",
      "",
      "Use search_codebase to locate files and read_source_file to read focused line ranges.",
      "The source reader accepts project-relative paths under source/ and tools/mcp/spartan_engine/.",
    ].join("\n");
  }
  if (uri === "spartan://agent/advice-to-maintainers") {
    return read_advice();
  }

  return null;
}

function json_rpc_result(id, result) {
  return {
    jsonrpc: "2.0",
    id,
    result,
  };
}

function json_rpc_error(id, code, message) {
  return {
    jsonrpc: "2.0",
    id: id ?? null,
    error: {
      code,
      message,
    },
  };
}

async function handle_http_rpc(message) {
  if (!message || typeof message !== "object" || message.jsonrpc !== "2.0") {
    return json_rpc_error(null, -32600, "invalid json-rpc request");
  }

  const has_id = Object.prototype.hasOwnProperty.call(message, "id");
  const id = message.id;
  const method = message.method;
  if (!has_id && method?.startsWith("notifications/")) {
    return null;
  }

  if (method === "initialize") {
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

  if (method === "ping") {
    return json_rpc_result(id, {});
  }

  if (method === "tools/list") {
    return json_rpc_result(id, {
      tools: http_tool_list(),
    });
  }

  if (method === "resources/list") {
    return json_rpc_result(id, {
      resultType: "complete",
      resources: http_resource_list(),
    });
  }

  if (method === "resources/templates/list") {
    return json_rpc_result(id, {
      resultType: "complete",
      resourceTemplates: http_resource_templates(),
    });
  }

  if (method === "resources/read") {
    const uri = message.params?.uri;
    const resource = [...resource_registry.values()].find((entry) => entry.uri === uri);
    const text = await read_resource(uri);
    if (!resource || text === null) {
      return json_rpc_error(id, -32602, `resource not found: ${uri}`);
    }

    return json_rpc_result(id, {
      resultType: "complete",
      contents: [
        {
          uri,
          mimeType: resource.mimeType,
          text,
        },
      ],
    });
  }

  if (method === "tools/call") {
    const name = message.params?.name;
    const args = message.params?.arguments ?? {};
    const tool = tool_registry.get(name);
    if (!tool) {
      return json_rpc_error(id, -32602, `unknown tool: ${name}`);
    }

    try {
      const parsed = parse_raw_shape(tool.inputSchema, args);
      if (!parsed.ok) {
        return json_rpc_result(id, tool_result(parsed.error));
      }

      const result = await tool.handler(parsed.value);
      return json_rpc_result(id, result);
    } catch (error) {
      return json_rpc_result(id, tool_result(structured_error(error.message)));
    }
  }

  return json_rpc_error(id, -32601, `method not found: ${method}`);
}

function send_http_json(response, status_code, payload) {
  const text = JSON.stringify(payload);
  response.writeHead(status_code, {
    "content-type": "application/json",
    "content-length": Buffer.byteLength(text),
    "access-control-allow-origin": "*",
  });
  response.end(text);
}

function start_http_server() {
  const http_server = http.createServer((request, response) => {
    const pathname = (request.url ?? "/").split("?")[0];

    if (request.method === "OPTIONS") {
      response.writeHead(204, {
        "access-control-allow-origin": "*",
        "access-control-allow-methods": "GET,POST,DELETE,OPTIONS",
        "access-control-allow-headers": "content-type,authorization,mcp-session-id,mcp-protocol-version",
        "access-control-expose-headers": "mcp-session-id",
      });
      response.end();
      return;
    }

    if (request.method === "GET" && pathname === "/health") {
      send_http_json(response, 200, {
        ok: true,
        server: "spartan-engine",
        endpoint: `http://127.0.0.1:${http_port}/mcp`,
        project_root,
        engine_host,
        engine_port: engine.port,
        default_engine_port: engine_port,
        codebase: codebase.status(),
      });
      return;
    }

    if (pathname === "/mcp" && request.method === "GET") {
      response.writeHead(405, {
        "allow": "POST, DELETE, OPTIONS",
        "access-control-allow-origin": "*",
      });
      response.end();
      return;
    }

    if (pathname === "/mcp" && request.method === "DELETE") {
      response.writeHead(204, {
        "access-control-allow-origin": "*",
      });
      response.end();
      return;
    }

    if (request.method !== "POST" || pathname !== "/mcp") {
      send_http_json(response, 404, {
        ok: false,
        error: "not found",
      });
      return;
    }

    let body = "";
    request.on("data", (chunk) => {
      body += chunk.toString("utf8");
      if (body.length > 8 * 1024 * 1024) {
        request.destroy();
      }
    });

    request.on("end", async () => {
      let message;
      try {
        message = JSON.parse(body);
      } catch {
        send_http_json(response, 400, json_rpc_error(null, -32700, "parse error"));
        return;
      }

      const messages = Array.isArray(message) ? message : [message];
      const results = [];
      for (const entry of messages) {
        const result = await handle_http_rpc(entry);
        if (result) {
          results.push(result);
        }
      }

      if (results.length === 0) {
        response.writeHead(202);
        response.end();
      } else {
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
  return http_server;
}

let active_http_server = null;
let shutting_down = false;

function close_all_clients()
{
  engine.close();
  for (const client of target_clients.values())
  {
    client.close();
  }
}

function shutdown(reason, exit_code = 0)
{
  if (shutting_down)
  {
    return;
  }
  shutting_down = true;
  if (revision_request_timer)
  {
    clearInterval(revision_request_timer);
    revision_request_timer = null;
  }
  const server_to_close = active_http_server;
  active_http_server = null;
  try
  {
    server_to_close?.close();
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

process.on("uncaughtException", (error) =>
{
  const message = error?.stack ?? error?.message ?? String(error);
  console.error(`spartan MCP uncaught exception: ${message}`);
  void append_debug_log({
    type: "server_uncaught_exception",
    source: "server",
    pid: process.pid,
    code: error?.code ?? null,
    error: message,
  });
  if (error?.code === "EPIPE")
  {
    shutdown("stdout_epipe", 0);
  }
});

process.on("unhandledRejection", (reason) =>
{
  const message = reason instanceof Error ? (reason.stack ?? reason.message) : String(reason);
  console.error(`spartan MCP unhandled rejection: ${message}`);
  void append_debug_log({
    type: "server_unhandled_rejection",
    source: "server",
    pid: process.pid,
    error: message,
  });
});

process.stdout.on("error", (error) =>
{
  if (error?.code === "EPIPE")
  {
    shutdown("stdout_epipe", 0);
    return;
  }
  console.error(`spartan MCP stdout error: ${error?.message ?? String(error)}`);
});

server.server.onerror = (error) =>
{
  console.error(`spartan MCP protocol error: ${error?.message ?? String(error)}`);
  void append_debug_log({
    type: "server_protocol_error",
    source: "server",
    pid: process.pid,
    error: error?.stack ?? error?.message ?? String(error),
  });
};

if (stdio_enabled)
{
  const transport = new StdioServerTransport();
  transport.onerror = (error) =>
  {
    console.error(`spartan MCP stdio transport error: ${error?.message ?? String(error)}`);
    void append_debug_log({
      type: "server_transport_error",
      source: "server",
      pid: process.pid,
      error: error?.stack ?? error?.message ?? String(error),
    });
  };
  await server.connect(transport);
  process.stdin.once("end", () => shutdown("stdin_end", 0));
  process.stdin.once("close", () => shutdown("stdin_close", 0));
}

if (http_enabled)
{
  active_http_server = start_http_server();
}

void ensure_advice().catch((error) =>
{
  console.error(`spartan MCP ensure_advice failed: ${error?.message ?? String(error)}`);
});
void ensure_headless_adopted();
start_revision_request_timer();

process.on("SIGINT", () => shutdown("SIGINT", 0));
process.on("SIGTERM", () => shutdown("SIGTERM", 0));
process.on("beforeExit", () => shutdown("beforeExit", 0));
