/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// viewpoints, batches, waiting and image comparison, the tools that drive other tools

import { register_agent_toolkit } from "../agent_toolkit.mjs";
import { current_engine, send_engine_command } from "../core/engine_session.mjs";
import { engine_host, read_only_mode } from "../core/options.mjs";
import { edit_tool, read_only, register_local_tool, tool_registry, tool_result } from "../core/registry.mjs";
import { find_engine_executable, wait_for_bridge } from "../headless.mjs";
import { project_root } from "../project_paths.mjs";
import { normalize_result, structured_error } from "../schemas.mjs";
import { shader_reload_status } from "./engine.mjs";
import { headless_running } from "./headless.mjs";

export const agent_toolkit = register_agent_toolkit({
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
  headless_running,
  shader_reload_status: () => shader_reload_status(current_engine().port),
});
