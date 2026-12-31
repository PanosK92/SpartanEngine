/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// runs the agent on a request, one at a time

import { CursorAgentError } from "./agent.mjs";
import { finalize_asset } from "./finalizer.mjs";
import { audit_and_correct, build, finish_unaudited, match_references, prepare, report, resolve_root } from "./phases.mjs";
import { RunSession } from "./session.mjs";

const phases = [prepare, build, match_references, finish_unaudited, resolve_root, audit_and_correct, finalize_asset, report];

async function run_session(args)
{
  if (!args.api_key)
  {
    return { ok: false, text: "Cursor API key is missing. Paste it into the MCP Assistant window first." };
  }

  const session = new RunSession(args);
  await session.open();
  try
  {
    for (const phase of phases)
    {
      const response = await phase(session);
      if (response)
      {
        return response;
      }
    }
  }
  catch (error)
  {
    if (session.focused_asset_run)
    {
      session.close_construction();
      if (session.cursor_run?.supports?.("cancel"))
      {
        void session.cursor_run.cancel().catch(() => {});
      }
    }
    try
    {
      await session.wait_for_tasks();
    }
    catch
    {
    }
    if (
      session.cursor_run?.supports?.("cancel") &&
      (
        error.message?.includes("within") || error.message?.includes("focused asset run exceeded")
      )
    )
    {
      void session.cursor_run.cancel().catch(() => {});
    }

    if (error instanceof CursorAgentError)
    {
      return await session.respond({ ok: false, text: `Cursor startup failed: ${error.message}` });
    }

    return await session.respond({ ok: false, text: `Assistant failed: ${error.message}` });
  }
  finally
  {
    try
    {
      await session.clean_up(session.cancel_message ? "cancelled" : "failure");
    }
    catch
    {
    }
    session.stop();
  }
}

let agent_run_queue = Promise.resolve();

export async function run_cursor_fallback(args)
{
  const previous_run = agent_run_queue;
  let release_run;
  agent_run_queue = new Promise((resolve) =>
  {
    release_run = resolve;
  });
  await previous_run;

  try
  {
    return await run_session(args);
  }
  finally
  {
    release_run();
  }
}
