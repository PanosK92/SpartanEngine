/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// time limits of a run and how much of them a command may still use

const maximum_cursor_run_ms = Number.parseInt(process.env.SPARTAN_CURSOR_MAX_RUN_MS ?? "360000", 10);

export const maximum_focused_asset_run_ms = Number.parseInt(
  process.env.SPARTAN_FOCUSED_ASSET_MAX_RUN_MS ?? "240000",
  10,
);

export const focused_finalization_reserve_ms = 45000;

export function is_engine_bridge_failure(result)
{
  const code = String(result?.code ?? "");
  const error = String(result?.error ?? "").toLowerCase();
  return (
    code === "engine_timeout" || code === "engine_connect_timeout" || error.includes("engine connection closed") ||
    error.includes("econnreset") ||
    error.includes("engine command") && error.includes("timed out") ||
    error.includes("engine connection") && error.includes("timed out")
  );
}

export function focused_command_timeout(context, requested_timeout)
{
  if (!context?.focused_deadline_at)
  {
    return requested_timeout;
  }
  const restoration_reserve =
    context.finalizing_asset && !context.restoring_asset_state ? context.finalization_restore_reserve_ms ?? 0 : 0;
  const remaining = context.focused_deadline_at - Date.now() - restoration_reserve;
  if (remaining <= 0)
  {
    throw new Error("focused asset run exceeded its deadline");
  }
  return Math.max(1, Math.min(requested_timeout, remaining));
}
