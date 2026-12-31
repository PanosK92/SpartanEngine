/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { current_engine, send_engine_command } from "../core/engine_session.mjs";
import { engine_host } from "../core/options.mjs";
import { edit_tool, read_only, register_local_tool, tool_registry, tool_result } from "../core/registry.mjs";
import { create_design_brief, design_template_names, suggest_scene_plan } from "../design_intelligence.mjs";
import { project_root } from "../project_paths.mjs";
import { audit_scene_layout, create_scene_plan, make_scene_plan_namespace, read_scene_plan } from "../scene_planning.mjs";
import { audit_scene_quality } from "../scene_quality.mjs";
import { normalize_result, output_schemas } from "../schemas.mjs";
import { positive_vector3, vector3 } from "./shapes.mjs";

async function current_scene_plan_namespace()
{
  const world = await send_engine_command("world_summary");
  return make_scene_plan_namespace({
    project_root,
    engine_host,
    engine_port: current_engine().port,
    world,
  });
}

const scene_zone = z.object({
  name: z.string().min(1),
  purpose: z.string().min(1),
  center: vector3,
  size: positive_vector3,
});
const scene_element = z.object({
  name: z.string().min(1),
  role: z.enum(["surface", "structure", "route", "functional", "furnishing", "prop", "detail", "light"]),
  zone: z.string().optional(),
  expected_size: positive_vector3.optional(),
  size_mode: z.enum(["individual", "aggregate"]).optional(),
  allow_axis_permutation: z.boolean().optional(),
  size_tolerance: z.number().min(0.05).max(2).optional(),
  support: z.enum(["ground", "surface", "wall", "ceiling", "suspended", "none"]),
  max_support_gap: z.number().min(0).max(10).optional(),
  max_intersection_depth: z.number().min(0).max(10).optional(),
  zone_tolerance: z.number().min(0).max(100).optional(),
  count: z.number().int().min(1).max(1000).optional(),
  clearance: z.number().min(0).max(1000).optional(),
  material_semantic: z.string().optional(),
  semantic_tags: z.array(z.string().min(1)).max(16).optional(),
});
const scene_relationship = z.object({
  subject: z.string().min(1),
  relation: z.enum(["on", "inside", "connected_to", "separated_from", "aligned_with", "beside"]),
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
  relationships: z.array(scene_relationship).max(512).optional(),
  lighting: z.object({
    intent: z.string().min(1),
    min_lights: z.number().int().min(1).max(64),
    max_lights: z.number().int().min(1).max(128).optional(),
    require_shadows: z.boolean().optional(),
  }),
  quality_goals: z.array(z.string()).max(32).optional(),
};

register_local_tool(
  "scene_visual_review",
  {
    title: "scene visual review",
    description: "Frame a complete entity hierarchy from one or more deliberate perspectives, capture each PNG as MCP image content, then restore the user's camera and selection. Framing fits the hierarchy bounds to the camera FOV.",
    inputSchema: {
      id: z.string().optional(),
      frame: z.boolean().optional(),
      views: z.array(z.enum(["perspective", "front", "back", "left", "right", "top"])).min(1).max(4).optional(),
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
    views = ["perspective", "top"],
    padding = 1.2,
    include_materials = true,
    path,
    settle_ms = 350,
    wait_ms = 5000,
  }) =>
  {
    const context = await send_engine_command("context_snapshot");
    let materials = null;
    if (id && include_materials)
    {
      materials = await send_engine_command("entity_render_materials", { id, include_descendants: true });
    }
    const renderer_debug = await send_engine_command("renderer_debug_get");
    const screenshot_tool = tool_registry.get("screenshot_take");
    const requested_views = frame
      ? views
      : ["current"];
    const review_views = [];
    const image_content = [];
    const original_camera = await send_engine_command("camera_snapshot");
    try
    {
      for (const view of requested_views)
      {
        let camera = await send_engine_command("camera_snapshot");
        if (frame)
        {
          camera = await send_engine_command("viewport_frame", { id, view, padding });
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
      const content = [{ type: "text", text: JSON.stringify(structured) }, ...image_content];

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
        await send_engine_command("camera_set_view", { position: original_camera.position, target: restore_target });
      }
      const selected_ids = context.selection?.selected_ids ?? [];
      await send_engine_command("selection_update", { action: "clear" });
      for (const selected_id of selected_ids)
      {
        await send_engine_command("selection_update", { action: "add", id: selected_id });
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
      overrides: z.record(z.string(), z.any()).optional(),
    },
    outputSchema: output_schemas.generic,
    annotations: read_only,
  },
  async ({
    prompt,
    template_name,
    root_name,
    overrides = {},
  }) =>
  {
    const brief = create_design_brief(prompt, { ...overrides, template_name, root_name });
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
  async (args) =>
  {
    const result = await create_scene_plan(args, await current_scene_plan_namespace());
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
  async ({ root_name }) =>
  {
    const result = await read_scene_plan(await current_scene_plan_namespace(), root_name);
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
  async (args) =>
  {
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
      required_roles: z.array(z.string().min(1)).max(32).optional(),
      max_duplicate_geometry:
        z.number().int().min(0).max(1000).optional(),
      min_collision_ratio: z.number().min(0).max(1).optional(),
    },
    outputSchema: output_schemas.scene_quality_audit,
    annotations: read_only,
  },
  async (args) =>
  {
    const result = await audit_scene_quality(send_engine_command, args);
    return tool_result(result);
  },
);
