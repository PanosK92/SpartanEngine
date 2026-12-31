/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// short readable text from whatever the agent or the engine answered

export function compact_text(text, max_length = 1800)
{
  const value = String(text ?? "").trim();
  if (value.length <= max_length)
  {
    return value;
  }

  return `${value.slice(0, max_length).trimEnd()}\n...`;
}

export function compact_line(text, max_length = 420)
{
  return compact_text(String(text ?? "").replace(/\s+/g, " "), max_length);
}

export function safe_json(value, max_length = 1200)
{
  try
  {
    return compact_text(JSON.stringify(value), max_length);
  }
  catch
  {
    return "";
  }
}

function text_from_value(value, seen = new Set(), depth = 0)
{
  if (value === undefined || value === null || depth > 5)
  {
    return "";
  }

  if (typeof value === "string" || typeof value === "number" || typeof value === "boolean")
  {
    return String(value).trim();
  }

  if (typeof value !== "object")
  {
    return "";
  }

  if (seen.has(value))
  {
    return "";
  }
  seen.add(value);

  const fields = [
    "message",
    "errorMessage",
    "error",
    "details",
    "detail",
    "reason",
    "code",
    "cause",
    "description",
    "result",
    "text",
    "status",
    "stderr",
    "stdout",
  ];
  const parts = [];
  for (const field of fields)
  {
    if (Object.prototype.hasOwnProperty.call(value, field))
    {
      const text = text_from_value(value[field], seen, depth + 1);
      if (text && !parts.includes(text))
      {
        parts.push(text);
      }
    }
  }

  if (Array.isArray(value))
  {
    for (const entry of value)
    {
      const text = text_from_value(entry, seen, depth + 1);
      if (text && !parts.includes(text))
      {
        parts.push(text);
      }
    }
  }

  if (parts.length > 0)
  {
    return parts.join("\n");
  }

  try
  {
    return JSON.stringify(value);
  }
  catch
  {
    return "";
  }
}

export async function run_failure_message(run, result)
{
  const id = result?.id ?? run?.id ?? "unknown";
  const details = [];
  const result_text = text_from_value(result);
  if (result_text && result_text !== id && result_text !== "error")
  {
    details.push(result_text);
  }

  const raw_result = safe_json(result);
  let latest_message = "";
  if (run?.supports?.("conversation"))
  {
    try
    {
      const conversation = await run.conversation();
      for (let i = conversation.length - 1; i >= 0; i--)
      {
        const text = text_from_value(conversation[i]);
        if (text.toLowerCase().includes("error") || text.toLowerCase().includes("failed"))
        {
          details.push(text);
          break;
        }
        if (!latest_message && text)
        {
          latest_message = text;
        }
      }

      if (!details.length && latest_message)
      {
        details.push(`Last Cursor message: ${latest_message}`);
      }
    }
    catch (error)
    {
      const detail = text_from_value(error);
      if (detail)
      {
        details.push(`Could not read run details: ${detail}`);
      }
    }
  }

  if (!details.length && raw_result)
  {
    details.push(`Raw result: ${raw_result}`);
  }

  if (!details.length)
  {
    details.push("No failure detail was returned by the Cursor SDK. This is usually a model, MCP server startup, or tool schema failure.");
  }

  const first_line = compact_line(`Cursor run failed: ${id}. ${details[0]}`);
  const extra = details.slice(1).map((detail) => compact_text(detail)).join("\n\n");
  return extra ? `${first_line}\n\n${extra}` : first_line;
}
