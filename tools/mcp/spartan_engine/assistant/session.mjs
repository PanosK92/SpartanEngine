/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// one run of the agent, its deadlines, its timers and everything it learned along the way

import { append_debug_log } from "../debug_log.mjs";
import { is_scene_stage_request } from "../intent_router.mjs";
import { cleanup_run_resources } from "../run_cleanup.mjs";
import { ActivityStream } from "./activity.mjs";
import { activity_from_event, is_engine_tool_event, is_named_tool_event, is_scene_mutation_event, object_contains } from "./events.mjs";
import { focused_finalization_reserve_ms, maximum_focused_asset_run_ms } from "./limits.mjs";
import { load_reference_images } from "./preparation.mjs";
import { asset_detail_budget, focused_asset_time_budget_ms } from "./prompts.mjs";
import { shared } from "./shared.mjs";

export class RunSession
{
  constructor({ prompt, brief = "", api_key, model_id, engine_host, engine_port, run, timeout_ms, engine_first_timeout_ms, intent = null, images = [] })
  {
    this.prompt = prompt;
    this.brief = brief;
    this.api_key = api_key;
    this.model_id = model_id;
    this.engine_host = engine_host;
    this.engine_port = engine_port;
    this.run = run;
    this.timeout_ms = timeout_ms;
    this.engine_first_timeout_ms = engine_first_timeout_ms;
    this.intent = intent;
    this.images = images;
    this.activity = new ActivityStream(run);
    this.cursor_run = null;
    this.focused_deadline_at = null;
    this.focused_construction_deadline_at = null;
    this.engine_tool_seen = false;
    this.scene_mutation_seen = false;
    this.cancel_message = "";
    this.guard_timer = null;
    this.wall_timer = null;
    this.idle_timer = null;
    this.last_activity_at = Date.now();
    this.visual_review_seen = false;
    this.cleanup_receipt = null;
    this.cleanup_snapshot = null;
  }

  // loads the reference images and makes this the run the agent's tool calls belong to
  async open()
  {
    this.image_load = await load_reference_images(this.images);
    if (this.image_load.loaded.length > 0 || this.image_load.skipped.length > 0)
    {
      this.run.receipt("reference images", { loaded: this.image_load.loaded, skipped: this.image_load.skipped });
    }
    this.prompt_images = this.image_load.images;
    this.prompt_image_paths = this.image_load.loaded;
    if (
      this.prompt_image_paths.length > 0 && this.intent?.kind === "asset_revise" && !this.intent?.greybox &&
      !is_scene_stage_request(this.prompt)
    )
    {
      this.intent = { ...this.intent, kind: "focused_asset", use_selected: false };
      this.run.receipt("reference image build", {
        reason: "attached images are a spec for a new asset, not a library revision",
      });
    }
    this.focused_asset_run = this.intent?.kind === "asset_revise" || this.intent?.kind === "focused_asset";
    this.focused_run_budget_ms = this.focused_asset_run
      ? focused_asset_time_budget_ms(this.prompt, this.prompt_image_paths.length > 0)
      : maximum_focused_asset_run_ms;
    this.context = {
      run: this.run,
      prompt: this.prompt,
      engine_host: this.engine_host,
      engine_port: this.engine_port,
      intent: this.intent,
      asset_budget: this.focused_asset_run ? asset_detail_budget(this.prompt) : null,
      focused_asset_run: this.focused_asset_run,
      owned_resource_paths: new Set(),
      focused_deadline_at: this.focused_deadline_at,
      focused_construction_deadline_at: this.focused_construction_deadline_at,
      construction_gate_closed: false,
      bridge_failure: "",
      mark_scene_mutation: () =>
      {
        this.scene_mutation_seen = true;
      },
      cancel_on_bridge_failure: (message) =>
      {
        this.cancel_message = message;
        if (this.focused_asset_run)
        {
          this.context.construction_gate_closed = true;
        }
        this.run.event("stage_note", { text: message });
        if (this.cursor_run?.supports?.("cancel"))
        {
          void this.cursor_run.cancel().catch(() => {});
        }
      },
    };
    this.context.mark_visual_review = () =>
    {
      this.visual_review_seen = true;
    };
    shared.context = this.context;
  }

  ensure_time(reserve_ms = 0)
  {
    if (this.focused_asset_run && this.focused_deadline_at && Date.now() + reserve_ms >= this.focused_deadline_at)
    {
      throw new Error(`focused asset run exceeded ${this.focused_run_budget_ms}ms`);
    }
  }

  close_construction()
  {
    if (!this.focused_asset_run)
    {
      return;
    }
    this.context.construction_gate_closed = true;
  }

  start_deadline(budget_ms)
  {
    if (!this.focused_asset_run)
    {
      return;
    }
    const total_ms = Number(budget_ms) > 0 ? Number(budget_ms) : this.focused_run_budget_ms;
    this.focused_deadline_at = Date.now() + total_ms;
    this.focused_construction_deadline_at = this.focused_deadline_at - focused_finalization_reserve_ms;
    this.context.focused_deadline_at = this.focused_deadline_at;
    this.context.focused_construction_deadline_at = this.focused_construction_deadline_at;
    this.context.construction_gate_closed = false;
  }

  async wait_for_tasks()
  {
    while (true)
    {
      await shared.command_queue;
      const pending_tasks = [...(this.context.assistant_async_task_promises ?? [])];
      if (pending_tasks.length === 0)
      {
        this.ensure_time();
        return;
      }
      const pending = Promise.all(pending_tasks);
      if (!this.focused_asset_run)
      {
        await pending;
        continue;
      }
      const remaining = this.focused_deadline_at - Date.now();
      if (remaining <= 0)
      {
        throw new Error("focused asset run exceeded its deadline");
      }
      const settled = await Promise.race([
        pending.then(() => true),
        new Promise((resolve) =>
        {
          const timer = setTimeout(() => resolve(false), remaining);
          timer.unref?.();
        }),
      ]);
      if (!settled)
      {
        throw new Error("assistant tasks did not settle before finalization");
      }
    }
  }

  async clean_up(outcome)
  {
    if (!this.focused_asset_run || this.cleanup_receipt)
    {
      return this.cleanup_receipt;
    }
    try
    {
      this.cleanup_receipt = await cleanup_run_resources({
        snapshot: this.cleanup_snapshot,
        final_prefab_path: this.context?.final_prefab_path ?? "",
        latest_prefab_path: this.context?.latest_prefab_path ?? "",
        protected_paths: ["cache/mcp/blockout/catalog.json", this.context?.catalog_path ?? ""].filter(Boolean),
        owned_paths: [...(this.context?.owned_resource_paths ?? [])],
        outcome,
      });
    }
    catch (error)
    {
      this.cleanup_receipt = {
        ok: false,
        outcome,
        error: `focused asset cleanup failed: ${error.message}`,
        removed: [],
        failed: [],
      };
    }
    try
    {
      this.run.receipt("focused asset cleanup", this.cleanup_receipt);
    }
    catch
    {
    }
    return this.cleanup_receipt;
  }

  async respond(response)
  {
    const outcome = response.ok
      ? "success"
      : (
          this.cancel_message || String(response.text ?? "").toLowerCase().includes("cancelled")
        )
        ? "cancelled"
        : "failure";
    const receipt = await this.clean_up(outcome);
    return receipt ? { ...response, cleanup_receipt: receipt } : response;
  }

  async observe(event)
  {
    this.last_activity_at = Date.now();
    const is_visual_review = is_named_tool_event(event, "scene_visual_review");
    const required_mesh_doctor_reviews = 2;
    const successful_visual_review =
      is_visual_review &&
      object_contains(event, (value) =>
        value.ok === true && Array.isArray(value.views) && value.views.length >= required_mesh_doctor_reviews &&
        value.views.every((review) =>
          review?.camera?.ok === true && review?.screenshot?.ok === true && review?.screenshot?.ready === true,
        ),
      );
    this.visual_review_seen ||= successful_visual_review;
    this.scene_mutation_seen ||= is_scene_mutation_event(event);
    if (!this.engine_tool_seen && is_engine_tool_event(event))
    {
      this.engine_tool_seen = true;
      this.run.event("stage_note", { text: "engine tool interaction confirmed" });
    }

    const activity = activity_from_event(event);
    if (activity)
    {
      this.activity.push(activity);
    }
  }

  async send_prompt(agent, prompt_text, options = {})
  {
    this.start_deadline(options.budget_ms);
    this.ensure_time();
    this.last_activity_at = Date.now();
    const extra_images = options.extra_images ?? [];
    const send_images = [...this.prompt_images.slice(0, Math.max(0, 5 - extra_images.length)), ...extra_images];
    this.cursor_run = await agent.send(
      send_images.length > 0 ? { text: prompt_text, images: send_images } : prompt_text,
      {
        onStep: ({ step }) =>
        {
          void this.observe(step);
        },
      },
    );
    this.run.receipt("cursor run", { id: this.cursor_run.id });

    const stream_task = this.cursor_run.stream ? (async () =>
    {
      for await (const event of this.cursor_run.stream())
      {
        await this.observe(event);
      }
    })().catch(() => {}) : Promise.resolve();

    const wait_tasks = [
      this.cursor_run.wait(),
      new Promise((_, reject) =>
      {
        this.idle_timer = setInterval(() =>
        {
          if (Date.now() - this.last_activity_at >= this.timeout_ms)
          {
            reject(new Error(`Cursor produced no activity within ${this.timeout_ms}ms.`));
          }
        }, 1000);
        this.idle_timer.unref?.();
      }),
    ];
    if (this.focused_asset_run)
    {
      wait_tasks.push(
        new Promise((resolve) =>
        {
          const remaining = Math.max(1, this.focused_construction_deadline_at - Date.now());
          this.wall_timer = setTimeout(
            () =>
            {
              this.close_construction();
              resolve({
                status: "completed",
                result: "Focused construction window ended; finalizing the current asset.",
                focused_construction_timeout: true,
              });
              if (this.cursor_run?.supports?.("cancel"))
              {
                void this.cursor_run.cancel().catch(() => {});
              }
            },
            remaining,
          );
          this.wall_timer.unref?.();
        }),
      );
    }
    const result = await Promise.race(wait_tasks);
    if (this.wall_timer)
    {
      clearTimeout(this.wall_timer);
      this.wall_timer = null;
    }
    if (this.idle_timer)
    {
      clearInterval(this.idle_timer);
      this.idle_timer = null;
    }
    if (this.focused_asset_run)
    {
      this.close_construction();
      if (result.focused_construction_timeout && this.cursor_run?.supports?.("cancel"))
      {
        void this.cursor_run.cancel().catch(() => {});
      }
    }
    await this.wait_for_tasks();
    await Promise.race([stream_task, new Promise((resolve) => setTimeout(resolve, 1000))]);
    await append_debug_log({
      type: "cursor_run_result",
      source: "cursor_agent",
      cursor_run_id: this.cursor_run.id,
      status: result.status,
      result: result.result ?? "",
    });
    this.activity.flush();
    return result;
  }

  // the timers must not outlive the run, and a later run must not lose its context to this one
  stop()
  {
    if (shared.context === this.context)
    {
      shared.context = null;
    }
    clearInterval(this.guard_timer);
    clearInterval(this.idle_timer);
    clearTimeout(this.wall_timer);
    this.activity.stop();
  }
}
