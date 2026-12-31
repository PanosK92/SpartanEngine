/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { read_advice } from "./advice_to_maintainers.mjs";
import { send_engine_command } from "./core/engine_session.mjs";
import { register_text_resource } from "./core/registry.mjs";
import { read_debug_log } from "./debug_log.mjs";
import { component_schema_markdown, construction_grammar_guide, edit_rules, engine_overview, parametric_modeling_guide, scene_planning_guide } from "./knowledge.mjs";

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
