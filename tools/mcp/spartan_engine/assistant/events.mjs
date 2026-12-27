/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// what an agent event means, the progress it reports and the tools it touched

import { compact_text } from "./text.mjs";
import { engine_tool_names, scene_mutating_tool_names } from "./tool_names.mjs";

function activity_text_from_value(value, seen = new Set(), depth = 0)
{
  if (value === undefined || value === null || depth > 5)
  {
    return "";
  }

  if (typeof value === "string")
  {
    return compact_text(value.replace(/\s+/g, " "), 220);
  }

  if (typeof value !== "object" || seen.has(value))
  {
    return "";
  }
  seen.add(value);

  if (Array.isArray(value))
  {
    for (const entry of value)
    {
      const text = activity_text_from_value(entry, seen, depth + 1);
      if (text)
      {
        return text;
      }
    }
    return "";
  }

  for (const field of ["text", "content", "message", "summary", "title", "name"])
  {
    if (Object.prototype.hasOwnProperty.call(value, field))
    {
      const text = activity_text_from_value(value[field], seen, depth + 1);
      if (text)
      {
        return text;
      }
    }
  }

  return "";
}

function tool_name_from_event(event)
{
  if (!event || typeof event !== "object")
  {
    return "";
  }

  return (
    event.name ?? event.toolName ?? event.tool_name ?? event.command ?? event.message?.args?.toolName ??
    event.message?.args?.command ??
    event.message?.type ??
    ""
  );
}

function is_generic_activity(text)
{
  const value = String(text ?? "").toLowerCase().replace(/\s+/g, " ").trim();
  return (
    value === "" || value === "thinking" || value === "writing" || value === "using mcp" || value === "using tool" ||
    value === "tool call" ||
    value === "callmcptool" ||
    value.includes("thinking") && value.length < 32 ||
    value.includes("writing") && value.length < 32
  );
}

function friendly_tool_status(name)
{
  const value = String(name ?? "").replaceAll("-", "_").toLowerCase();
  if (!value || value === "callmcptool" || value === "tool" || value === "mcp")
  {
    return "using Spartan engine tools";
  }

  if (engine_tool_names.has(value))
  {
    return `using ${value}`;
  }

  return `using ${String(name).replaceAll("_", " ")}`;
}

export function activity_from_event(event)
{
  if (!event || typeof event !== "object")
  {
    return "";
  }

  if (event.type === "thinking")
  {
    const text = activity_text_from_value(event.text ?? event);
    return text && !is_generic_activity(text) ? `Thinking: ${text}` : "";
  }

  if (event.type === "assistant" || event.type === "assistantMessage")
  {
    const text = activity_text_from_value(event);
    if (!text || is_generic_activity(text))
    {
      return "";
    }

    return text.toLowerCase().startsWith("progress:") ? text.replace(/^progress:\s*/i, "") : `Cursor: ${text}`;
  }

  const name = tool_name_from_event(event);
  if (name)
  {
    return friendly_tool_status(name);
  }

  if (event.type)
  {
    const text = `Cursor ${String(event.type).replaceAll("_", " ")}`;
    return is_generic_activity(text) ? "" : text;
  }

  return "";
}

function value_contains(value, predicate, seen = new Set(), depth = 0)
{
  if (value === undefined || value === null || depth > 6)
  {
    return false;
  }

  if (typeof value === "string")
  {
    return predicate(value);
  }

  if (typeof value !== "object" || seen.has(value))
  {
    return false;
  }
  seen.add(value);

  if (Array.isArray(value))
  {
    return value.some((entry) => value_contains(entry, predicate, seen, depth + 1));
  }

  for (const [key, entry] of Object.entries(value))
  {
    if (predicate(key) || value_contains(entry, predicate, seen, depth + 1))
    {
      return true;
    }
  }

  return false;
}

export function object_contains(value, predicate, seen = new Set(), depth = 0)
{
  if (value === undefined || value === null || typeof value !== "object" || seen.has(value) || depth > 8)
  {
    return false;
  }
  seen.add(value);
  if (predicate(value))
  {
    return true;
  }
  if (Array.isArray(value))
  {
    return value.some((entry) => object_contains(entry, predicate, seen, depth + 1));
  }
  return Object.values(value).some((entry) => object_contains(entry, predicate, seen, depth + 1));
}

export function is_engine_tool_event(value)
{
  return value_contains(value, (text) =>
  {
    const normalized = text.toLowerCase().replaceAll("-", "_");
    return normalized.includes("spartan_engine") || engine_tool_names.has(normalized);
  });
}

function is_tool_event(value)
{
  return value_contains(value, (text) =>
  {
    const normalized = text.toLowerCase();
    return normalized === "toolcall" || normalized === "tool_call" || normalized === "mcp" || normalized.includes("callmcptool");
  });
}

export function is_named_tool_event(value, tool_name)
{
  if (!is_tool_event(value))
  {
    return false;
  }

  return value_contains(value, (text) => text.toLowerCase().replaceAll("-", "_").includes(tool_name));
}

export function is_scene_mutation_event(value)
{
  if (!is_tool_event(value))
  {
    return false;
  }
  if (is_named_tool_event(value, "async_task_start"))
  {
    return false;
  }
  return value_contains(value, (text) =>
  {
    const normalized = text.toLowerCase().replaceAll("-", "_");
    return [...scene_mutating_tool_names].some((tool_name) => normalized.includes(tool_name));
  });
}
