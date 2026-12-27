/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// a run step by step. a phase that returns a response ends it

import { infer_design_template } from "../design_intelligence.mjs";
import { is_scene_stage_request } from "../intent_router.mjs";
import { snapshot_run_resources } from "../run_cleanup.mjs";
import { audit_scene_layout } from "../scene_planning.mjs";
import { audit_scene_quality, infer_required_features, prop_quality_profile } from "../scene_quality.mjs";
import { get_project_root } from "../shared_codebase.mjs";
import { resolve_world_resource_directory } from "../world_asset_catalog.mjs";
import { dispose_cached_agent, get_agent } from "./agent.mjs";
import { load_reference_images, prepare_asset_library_context, prepare_asset_reuse_plan, prepare_asset_revision, prepare_scene_build_plan } from "./preparation.mjs";
import { asset_build_is_incomplete, authored_part_count, build_prompt, incomplete_asset_continue_prompt, visual_match_prompt } from "./prompts.mjs";
import { capture_mesh_doctor_review } from "./reviews.mjs";
import { prepare_focused_asset_root, recover_new_build_intent, resolve_quality_root, resolve_selected_quality_root, scene_plan_root_name } from "./roots.mjs";
import { compact_line, run_failure_message, safe_json } from "./text.mjs";

// reads the engine and the library and opens the asset or the root the work goes under
export async function prepare(session)
{
  const { context, run, prompt, brief, api_key, model_id, engine_host, engine_port, focused_asset_run } = session;
  session.agent = await run.stage("Prepare Cursor", "starting or reusing the Cursor agent", () => get_agent({ api_key, model_id, engine_host, engine_port, run }));
  session.snapshot = await run.stage("Read Context", "reading engine state for Cursor", () => run.tool("context_snapshot"));
  context.resource_directory =
    await resolve_world_resource_directory((command, args) => run.tool(command, args, 60000), session.snapshot.world);
  if (focused_asset_run)
  {
    session.cleanup_snapshot = await snapshot_run_resources({
      project_root: get_project_root(),
      resource_directory: context.resource_directory,
    });
  }
  session.intent = recover_new_build_intent(prompt, session.intent, run);
  context.intent = session.intent;
  session.prepared_plan = await run.stage(
    "Design Scene",
    "inferring scale, layout, circulation, and functional requirements",
    () => prepare_scene_build_plan({ prompt, intent: session.intent, run }),
  );
  context.prepared_plan = session.prepared_plan?.plan ?? null;
  session.prepared_assets = await run.stage(
    "Search Asset Library",
    "finding current reusable assets for this request",
    () => prepare_asset_library_context(context, prompt, session.prepared_plan),
  );
  session.reuse_plan = await run.stage(
    "Match Library To Scene",
    "checking the library for every object this scene needs",
    () => prepare_asset_reuse_plan(context, run, brief, session.prepared_plan),
  );
  session.initial_root = null;
  session.revision = null;
  if (session.intent?.kind === "asset_revise")
  {
    session.revision = await run.stage(
      "Open Asset For Revision",
      "loading the asset the request names",
      () => prepare_asset_revision({ context, intent: session.intent, run }),
    );
    context.asset_revision = session.revision;
    if (!session.revision?.root_id)
    {
      if ((session.revision?.ambiguous ?? []).length > 0)
      {
        throw new Error("the revision target is ambiguous, select the asset in Mesh Doctor or name it explicitly");
      }
      if (session.revision?.candidate_error)
      {
        throw new Error(`${session.revision.candidate_error}, select the asset in Mesh Doctor or name it explicitly`);
      }
      run.receipt("asset revision declined", { reason: "named asset is not in the library, creating a new one" });
      session.revision = null;
      context.asset_revision = null;
      session.intent = { ...session.intent, kind: "focused_asset", use_selected: false };
      context.intent = session.intent;
    }
    if (session.revision?.root_id)
    {
      context.authoring_prefab_path = session.revision.candidate_path;
      context.candidate_generation = session.revision.candidate_generation;
      session.initial_root = { id: session.revision.root_id, name: session.revision.root_name };
      session.scene_mutation_seen = true;
      context.authoring_root_id = session.revision.root_id;

      // the router guessed the root name from the user's words, the catalog knows the real one, and the
      // quality gate downstream resolves the root by that name
      if (session.revision.root_name !== session.intent.target_name)
      {
        session.intent = { ...session.intent, target_name: session.revision.root_name };
        context.intent = session.intent;
      }
    }
  }

  if (!session.revision && session.intent?.target_name && focused_asset_run)
  {
    session.initial_root = await run.stage(
      "Prepare Asset Workspace",
      "creating an isolated root for focused asset work",
      () => prepare_focused_asset_root(run, session.snapshot, session.intent.target_name),
    );
    session.scene_mutation_seen = Boolean(session.initial_root?.id);
    // remembering the root is what lets the save path collapse it, a save of anything else is a scene
    // and has to be left alone
    context.authoring_root_id = session.initial_root?.id ?? null;
    context.authoring_prefab_path = session.initial_root?.prefab_path ?? null;
    await run.tool("mesh_doctor_open", {}, 10000);
  }
  const should_focus_build = session.intent?.kind === "scene_rebuild" || session.intent?.live_scene_action;
  if (should_focus_build && (session.intent?.target_name || session.intent?.use_selected))
  {
    const resolved_initial_root = session.initial_root
      ? { ok: true, root: session.initial_root }
      : session.intent.target_name
        ? await resolve_quality_root(run, session.intent.target_name, 1)
        : await resolve_selected_quality_root(run);
    if (resolved_initial_root.ok && resolved_initial_root.root?.id && !focused_asset_run)
    {
      await run.stage(
        "Focus Build Location",
        "moving the editor camera to the build",
        () => run.tool("viewport_frame", { id: resolved_initial_root.root.id, view: "perspective", padding: 1.35 }),
      );
    }
  }
}

// the build itself, asked for once more when the agent only talked about it
export async function build(session)
{
  const { run, prompt, brief, engine_first_timeout_ms, prompt_image_paths, focused_asset_run, agent, snapshot, prepared_plan, prepared_assets, reuse_plan } = session;
  session.cursor_result = await run.stage("Plan And Act", "waiting for Cursor to use Spartan tools", async () =>
  {
    const engine_tool_deadline_at = Date.now() + engine_first_timeout_ms;
    session.guard_timer = setInterval(() =>
    {
      if (session.engine_tool_seen || session.cancel_message)
      {
        clearInterval(session.guard_timer);
        return;
      }
      if (Date.now() < engine_tool_deadline_at)
      {
        return;
      }

      session.cancel_message = `cancelled, no Spartan engine tool was used within ${engine_first_timeout_ms}ms`;
      session.close_construction();
      run.event("stage_note", { text: session.cancel_message });
      if (session.cursor_run?.supports?.("cancel"))
      {
        void session.cursor_run.cancel().catch(() => {});
      }
    }, 1000);
    session.guard_timer.unref?.();

    return session.send_prompt(
      agent,
      build_prompt(
        prompt,
        snapshot,
        session.intent,
        prepared_plan,
        prepared_assets,
        brief,
        reuse_plan,
        session.revision,
        session.initial_root,
        prompt_image_paths,
      ),
    );
  });

  if (
    session.cursor_result.status !== "error" && session.cursor_result.status !== "cancelled" && !focused_asset_run &&
    !session.scene_mutation_seen &&
    (
      session.intent?.kind === "scene_rebuild" || session.intent?.live_scene_action
    )
  )
  {
    run.receipt("engine build retry", {
      reason: "Cursor completed without using a Spartan engine tool",
      target_name: session.intent.target_name ?? "",
    });
    session.cursor_result = await run.stage(
      "Retry Engine Build",
      "requiring direct Spartan scene construction",
      () => session.send_prompt(
        agent,
        [
          "Continue the original live scene construction now.",
          "Your previous response completed without changing Spartan Engine.",
          "Your first action must call the spartan_engine_command custom tool with command context_snapshot and arguments {}.",
          "Continue using spartan_engine_command for native scene reads and edits.",
          `Required root entity: ${session.intent.target_name}.`,
          "Do not answer with a plan or explanation. Perform the complete build, audits, visual review, and corrections.",
          `Original request: ${prompt}`,
        ].join("\n"),
      ),
    );
  }

  if (session.cursor_result.status === "error")
  {
    const failure_message = await run_failure_message(session.cursor_run, session.cursor_result);
    run.receipt("cursor failure", {
      id: session.cursor_result.id ?? session.cursor_run?.id,
      status: session.cursor_result.status,
      detail: compact_line(failure_message),
    });
    await dispose_cached_agent();
    return session.respond({ ok: false, text: failure_message });
  }

  if (session.cursor_result.status === "cancelled" || session.cancel_message)
  {
    return session.respond({ ok: false, text: session.cancel_message || "Cursor run was cancelled." });
  }
}

// keeps a photographed asset going until it looks like the photo
export async function match_references(session)
{
  const { context, run, prompt, prompt_image_paths, focused_asset_run, focused_run_budget_ms, agent } = session;
  if (
    focused_asset_run && prompt_image_paths.length > 0 && context.authoring_root_id &&
    session.cursor_result.status !== "error" &&
    session.cursor_result.status !== "cancelled"
  )
  {
    const built = await run.tool("entity_get", { id: context.authoring_root_id, recursive: true }, 10000);
    if (built?.ok && asset_build_is_incomplete(built.entity, prompt))
    {
      run.receipt("incomplete asset continue", {
        parts: authored_part_count(built.entity),
        root_id: context.authoring_root_id,
      });
      session.cursor_result = await run.stage(
        "Continue Incomplete Asset",
        "the first window ended before the asset was recognisable",
        () => session.send_prompt(
          agent,
          incomplete_asset_continue_prompt(prompt, context.authoring_root_id, built.entity),
          { budget_ms: focused_run_budget_ms },
        ),
      );
    }
  }

  if (
    focused_asset_run && prompt_image_paths.length > 0 && context.authoring_root_id &&
    session.cursor_result.status !== "error"
  )
  {
    for (let pass = 1; pass <= 2; pass++)
    {
      const review = await run.stage(
        `Capture Reference Match ${pass}`,
        "screenshotting the current asset against the reference",
        () => capture_mesh_doctor_review(run, context.authoring_root_id, `match_${pass}`),
      );
      const extra_images = review?.path ? (await load_reference_images([review.path])).images : [];
      run.receipt("reference match capture", { pass, ok: review?.ok === true, path: review?.path ?? "" });
      session.cursor_result = await run.stage(
        `Match Reference ${pass}`,
        "continuing construction until the asset matches the photo",
        () => session.send_prompt(
          agent,
          visual_match_prompt(prompt, context.authoring_root_id, pass),
          { extra_images, budget_ms: focused_run_budget_ms },
        ),
      );
      if (session.cursor_result.status === "error" || session.cursor_result.status === "cancelled")
      {
        break;
      }
    }
  }
}

// requests with nothing to audit end here
export async function finish_unaudited(session)
{
  const { prompt, focused_asset_run } = session;
  if (!session.scene_mutation_seen && (session.intent?.kind === "scene_rebuild" || session.intent?.live_scene_action))
  {
    return session.respond({
      ok: false,
      text: "Cursor completed twice without using a Spartan engine tool. No scene changes were made.",
    });
  }

  if (session.intent?.greybox || is_scene_stage_request(prompt))
  {
    return session.respond({ ok: true, text: session.cursor_result.result?.trim() || "Done." });
  }

  const is_scene_construction =
    session.intent?.kind === "scene_rebuild" || session.intent?.live_scene_action || focused_asset_run;
  if (!is_scene_construction || (!session.intent?.target_name && !session.intent?.use_selected))
  {
    return session.respond({ ok: true, text: session.cursor_result.result?.trim() || "Done." });
  }
}

// finds what was built
export async function resolve_root(session)
{
  const { context, run, focused_asset_run } = session;
  const found = await run.stage(
    "Resolve Quality Root",
    "finding the completed scene hierarchy",
    async () =>
    {
      if (focused_asset_run && context.authoring_root_id)
      {
        const entity = await run.tool("entity_get", { id: context.authoring_root_id });
        if (entity.ok && entity.entity)
        {
          return { ok: true, root: entity.entity, resolution: "authoring_root" };
        }
      }
      return session.intent.target_name
        ? resolve_quality_root(
            run,
            session.intent.target_name,
            focused_asset_run ? 1 : 10,
            { exact_only: focused_asset_run },
          )
        : resolve_selected_quality_root(run);
    },
  );
  session.root_id = found.root?.id;
  session.root_name = scene_plan_root_name(found.root, session.intent.target_name);
  if (!found.ok || !session.root_id)
  {
    return session.respond({
      ok: false,
      text: `Scene quality gate could not resolve root entity ${session.root_name}.`,
    });
  }

  if (!focused_asset_run)
  {
    await run.stage(
      "Focus Completed Build",
      "framing the constructed scene",
      () => run.tool("viewport_frame", { id: session.root_id, view: "perspective", padding: 1.35 }),
    );
  }
}

// audits the result and lets the agent correct what failed
export async function audit_and_correct(session)
{
  const { run, prompt, focused_asset_run, agent, prepared_plan } = session;
  const send_command = (name, args) => run.tool(name, args);
  const plan = prepared_plan?.plan ?? null;
  const planned_elements = plan?.elements ?? [];
  session.focused_asset = focused_asset_run;
  const audit_args = session.focused_asset
    ? { id: session.root_id, ...prop_quality_profile, profile: "prop" }
    : {
        id: session.root_id,
        required_features: infer_required_features(prompt),
        scene_type: infer_design_template(prompt),
        planned_element_count: planned_elements.reduce((total, element) => total + (element.count ?? 1), 0),
        required_roles: [...new Set(planned_elements.flatMap((element) => element.semantic_tags ?? []))],
      };
  session.audit = await run.stage(
    session.focused_asset ? "Audit Prop Quality" : "Audit Scene Quality",
    session.focused_asset
      ? "checking for renderable material content"
      : "checking geometry, materials, features, and lighting",
    () => audit_scene_quality(send_command, audit_args),
  );
  const layout_audit_args = { id: session.root_id, root_name: session.root_name };
  const audit_current_layout = async () =>
  {
    if (session.focused_asset)
    {
      return { ok: true, pass: true, skipped: true, reason: "focused assets use geometry and visual quality gates" };
    }
    return audit_scene_layout(send_command, { ...layout_audit_args, plan });
  };
  session.layout_audit = session.focused_asset
    ? await audit_current_layout()
    : await run.stage(
      "Audit Scene Layout",
      "checking scale, support, relationships, and lighting",
      audit_current_layout,
    );
  session.final_result = session.cursor_result;

  const correction_attempts = session.focused_asset ? 0 : 2;
  for (
    let attempt = 1;
    attempt <= correction_attempts &&
    (
      !session.audit.pass || !session.layout_audit.pass || !session.visual_review_seen
    );
    attempt++
  )
  {
    const correction_prompt = [
      "Perform a quality correction pass on the live Spartan Engine scene.",
      `Original request: ${prompt}`,
      `Root entity: ${session.root_name}, id ${session.root_id}.`,
      `Quality audit: ${safe_json(session.audit, 3500)}`,
      `Layout audit: ${safe_json(session.layout_audit, 5000)}`,
      "If the generic scene plan is missing or invalid, call scene_plan_create first with realistic expected dimensions, zones, support modes, relationships, and lighting intent inferred from the original request.",
      "Call scene_visual_review on the root with perspective and top views, then inspect both images.",
      "Fix every failed scene_layout_audit and scene_quality_audit check, including every render component listed by collision_coverage, plus the most visible weakness in the image.",
      "Keep entities aligned with plan element names, plan_element values, semantic_tags, and repeated instances so the layout audit can verify the authored result.",
      "Use generated or compound geometry, semantic palette materials, descriptive feature names, snapping, and calibrated lighting as needed.",
      "Use entity_create_light for lights and mesh_physics_bind or compound_create for collidable generated geometry. Do not expand these atomic tools into probe and component-setting sequences.",
      "Resolve every correction parent from the current scene and use the returned id. Never retry a missing parent with another guessed id.",
      "Preserve all good existing work and keep every addition under the root.",
      "Call scene_layout_audit and scene_quality_audit after corrections and do not report completion unless both pass.",
    ].join("\n");

    session.final_result = await run.stage(
      `Quality Correction ${attempt}`,
      "waiting for visual review and targeted corrections",
      () => session.send_prompt(agent, correction_prompt),
    );
    if (session.final_result.status === "error" || session.final_result.status === "cancelled")
    {
      const failure_message = await run_failure_message(session.cursor_run, session.final_result);
      return session.respond({
        ok: false,
        text: `Scene was edited, but quality correction failed: ${failure_message}`,
      });
    }

    const corrected_root = session.intent?.use_selected
      ? await resolve_selected_quality_root(run)
      : await resolve_quality_root(run, session.intent.target_name ?? session.root_name);
    if (corrected_root.ok && corrected_root.root?.id)
    {
      session.root_id = corrected_root.root.id;
      session.root_name = scene_plan_root_name(corrected_root.root, session.root_name);
      audit_args.id = session.root_id;
      layout_audit_args.id = session.root_id;
      layout_audit_args.root_name = session.root_name;
    }

    session.audit = await run.stage(
      `Verify Quality ${attempt}`,
      "rechecking the corrected scene",
      () => audit_scene_quality(send_command, audit_args),
    );
    session.layout_audit = await run.stage(
      `Verify Layout ${attempt}`,
      "rechecking scale, support, relationships, and lighting",
      audit_current_layout,
    );
  }
}

// cleans up and says what came of it
export async function report(session)
{
  const { run, prompt_image_paths, focused_asset } = session;
  const resource_cleanup = focused_asset
    ? { ok: true, removed: [], orphan_count: 0, scoped: true }
    : await run.stage(
        "Clean World Resources",
        "removing unreferenced world assets",
        () => run.tool("world_resources_clean", {}),
      );
  if (focused_asset && (!session.asset_prefab?.ok || !session.asset_prefab.registration?.ok))
  {
    return session.respond({
      ok: false,
      text: [
        session.revision
          ? "The revision could not be packaged as a review candidate. The registered asset was not changed."
          : "The asset was built but could not be saved, so there is no reusable prefab.",
        `Prefab save error: ${session.asset_prefab?.error ?? "none"}`,
        session.revision
          ? `Candidate packaging error: ${session.asset_prefab?.registration?.error ?? "candidate packaging never ran"}`
          : `Catalog registration error: ${session.asset_prefab?.registration?.error ?? "the registration never ran"}`,
        `Root entity: ${session.root_name}, id ${session.root_id}.`,
        "Run-scoped cleanup removes generated files that the final prefab does not reach.",
      ].join("\n"),
    });
  }
  if (!session.audit.pass || !session.layout_audit.pass || !session.visual_review_seen)
  {
    return session.respond({
      ok: false,
      text: [
        "Scene was edited, but the quality gate remains incomplete.",
        `Quality audit: ${safe_json(session.audit, 2500)}`,
        `Layout audit: ${safe_json(session.layout_audit, 3500)}`,
        `Visual review completed: ${session.visual_review_seen}.`,
        focused_asset
          ? "Run-scoped cleanup receipt attached."
          : (
              resource_cleanup.ok
                ? `World resources cleaned: ${(resource_cleanup.removed ?? []).length} unused files removed, ${resource_cleanup.orphan_count ?? 0} undeleted orphans.`
                : `World resource cleanup failed for ${(resource_cleanup.failed ?? []).length} files.`
            ),
        focused_asset
          ? "Final-state audits are authoritative."
          : "Final-state audits are authoritative for plan and correction completion.",
      ].join("\n"),
    });
  }

  return session.respond({
    ok: true,
    text: [
      focused_asset
        ? (
            session.revision
              ? `Revision candidate for ${session.revision.asset_name} is ready for review.`
              : `Focused asset ${session.root_name} completed.`
          )
        : (
            session.final_result.result?.trim() || session.cursor_result.result?.trim() || "Done."
          ),
      focused_asset
        ? (
            prompt_image_paths.length > 0
              ? "Prefab saved. Compare Mesh Doctor to your reference photo. If the silhouette still does not match, send another prompt describing what to change."
              : "Prop quality passed: renderable material content and perspective review are complete."
          )
        : `Quality gates passed: content ${session.audit.score}/100, layout ${session.layout_audit.score}/100, visual review complete.`,
      ...(session.asset_prefab?.ok
        ? [
            session.revision
              ? `Candidate saved to ${session.asset_prefab.path}. The registered asset is unchanged.`
              : `Prefab saved to ${session.asset_prefab.path}.`,
            session.asset_prefab.game_ready?.renderers_before > session.asset_prefab.game_ready?.renderers_after
              ? `Game ready pass merged ${session.asset_prefab.game_ready.renderers_before} meshes down to ${session.asset_prefab.game_ready.renderers_after} by material.`
              : "Game ready pass found nothing to merge.",
          ]
        : []),
      ...(session.revision && session.asset_prefab?.registration?.ok
        ? [`Apply or discard candidate generation ${session.asset_prefab.registration.generation} by saying so here.`]
        : []),
      focused_asset
        ? "Run-scoped cleanup receipt attached."
        : (
            resource_cleanup.ok
              ? `World resources cleaned: ${(resource_cleanup.removed ?? []).length} unused files removed, ${resource_cleanup.orphan_count ?? 0} undeleted orphans.`
              : `World resource cleanup failed for ${(resource_cleanup.failed ?? []).length} files.`
          ),
    ].join("\n"),
  });
}
