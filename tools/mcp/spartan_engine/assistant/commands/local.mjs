/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// commands answered before the resource directory is needed

import { get_shared_codebase } from "../../shared_codebase.mjs";
import { list_entity_children } from "../entities.mjs";
import { wait_for_screenshot } from "../reviews.mjs";

// an answer ends the command, undefined hands it on to the engine as it is
export const local_commands = {
  async entity_list_children({ run, args })
  {
    return list_entity_children(run, args);
  },

  async spartan_engine_command({ context, args, dispatch })
  {
    const inner = String(args.command ?? args.name ?? args.tool ?? "").trim();
    if (!inner)
    {
      return {
        ok: false,
        error: "spartan_engine_command needs a command name, pass {command, args}",
        code: "invalid_arguments",
      };
    }
    const inner_args =
      args.args && typeof args.args === "object"
        ? args.args
        : args.arguments && typeof args.arguments === "object"
          ? args.arguments
          : Object.fromEntries(Object.entries(args).filter(([key]) => !["command", "name", "tool"].includes(key)));
    return dispatch(context, inner, inner_args);
  },

  async mesh_doctor_select({ run, args })
  {
    if (args.entity_id)
    {
      return run.tool("mesh_doctor_preview_entity", { id: args.entity_id }, 10000);
    }
  },

  async entity_set_active({ run, args })
  {
    const requested = args.active ?? args.value;
    const active =
      typeof requested === "string" ?
        !["false", "0", "no", "off"].includes(requested.toLowerCase()) :
        Boolean(requested);
    return run.tool("entity_update", { id: args.id ?? args.entity_id, active }, 10000);
  },

  async wait_for_screenshot({ args })
  {
    const screenshot_path = args.path ?? args.file_path;
    if (!screenshot_path)
    {
      return { ok: false, ready: false, error: "screenshot path is required" };
    }
    const ready = await wait_for_screenshot(screenshot_path, args.wait_ms ?? 10000);
    return {
      ok: ready,
      ready,
      path: screenshot_path,
      ...(ready ? {} : { error: "screenshot was not written before the timeout" }),
    };
  },

  async search_codebase({ args })
  {
    const query = String(args.query ?? "").trim();
    if (!query)
    {
      return { ok: false, error: "query is required" };
    }
    const codebase = get_shared_codebase();
    return { ok: true, ready: codebase.status().ready, query, results: await codebase.search(query, args.top_k ?? 8) };
  },

  async read_source_file({ args })
  {
    try
    {
      return {
        ok: true,
        ...await get_shared_codebase().read_file(
          args.path,
          { start_line: args.start_line ?? 1, line_count: args.line_count ?? 160 },
        ),
      };
    }
    catch (error)
    {
      return { ok: false, error: error.message };
    }
  },
};
