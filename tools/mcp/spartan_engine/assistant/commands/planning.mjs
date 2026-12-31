/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// scene plans, construction grammars and the audits that check them

import { suggest_construction_grammars } from "../../construction_grammar.mjs";
import { create_design_brief, suggest_scene_plan } from "../../design_intelligence.mjs";
import { audit_scene_layout } from "../../scene_planning.mjs";
import { audit_scene_quality, prop_quality_profile } from "../../scene_quality.mjs";
import { create_construction_grammar } from "../meshes.mjs";
import { review_scene } from "../reviews.mjs";

// an answer ends the command, undefined hands it on to the engine as it is
export const planning_commands = {
  async scene_plan_create({ context, args })
  {
    if (!args.plan || typeof args.plan !== "object" || Array.isArray(args.plan))
    {
      return { ok: false, error: "plan must be an object" };
    }
    context.prepared_plan = args.plan;
    return { ok: true, plan: args.plan };
  },

  async scene_plan_suggest({ args })
  {
    const brief = create_design_brief(args.request ?? args.prompt ?? "", { ...args, root_name: args.root_name });
    const plan = suggest_scene_plan(brief);
    return { ok: plan.ok !== false, brief, plan };
  },

  async construction_grammar_suggest({ args })
  {
    return { ok: true, suggestions: suggest_construction_grammars(args.purpose, args.limit ?? 5) };
  },

  async construction_grammar_create({ run, args })
  {
    return create_construction_grammar(run, args);
  },

  async scene_quality_audit({ context, run, args })
  {
    return audit_scene_quality(
      (name, value) => run.tool(name, value),
      {
        ...args,
        id: args.id ?? args.root_id,
        ...(context.focused_asset_run
          ? { ...prop_quality_profile, required_features: [], required_roles: [], profile: "prop" }
          : {}),
      },
    );
  },

  async scene_layout_audit({ context, run, args })
  {
    const root_name = args.root_name ?? context.intent?.target_name ?? "";
    return audit_scene_layout(
      (name, value) => run.tool(name, value),
      { ...args, id: args.id ?? args.root_id, root_name, plan: args.plan ?? context.prepared_plan ?? null },
    );
  },

  async scene_visual_review({ context, run, args })
  {
    if (context.focused_asset_run)
    {
      return { ok: false, deferred: true, error: "focused asset review runs once after final save" };
    }
    const review = await review_scene(run, args);
    if (review.ok)
    {
      context.mark_visual_review?.();
    }
    return review;
  },
};
