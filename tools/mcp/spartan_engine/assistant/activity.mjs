/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the agent streams its thoughts in fragments, this puts them back together a sentence at a time

import { compact_line } from "./text.mjs";

export class ActivityStream
{
  constructor(run)
  {
    this.run = run;
    this.buffer = "";
    this.prefix = "";
    this.last_emitted = "";
    this.timer = null;
  }

  emit(text)
  {
    const value = compact_line(text);
    if (!value || value === this.last_emitted)
    {
      return;
    }
    this.last_emitted = value;
    this.run.event("stage_note", { text: value });
  }

  flush()
  {
    if (this.timer)
    {
      clearTimeout(this.timer);
      this.timer = null;
    }
    const text = this.buffer.trim();
    if (text)
    {
      this.emit(`${this.prefix}${text}`);
    }
    this.buffer = "";
    this.prefix = "";
  }

  push(activity)
  {
    const match = activity.match(/^(Cursor: |Thinking: )(.*)$/);
    if (!match)
    {
      this.flush();
      this.emit(activity);
      return;
    }

    const prefix = match[1];
    const chunk = match[2].trim();
    if (!chunk)
    {
      return;
    }
    if (this.prefix && this.prefix !== prefix)
    {
      this.flush();
    }
    this.prefix = prefix;

    if (!this.buffer)
    {
      this.buffer = chunk;
    }
    else if (chunk.startsWith(this.buffer))
    {
      this.buffer = chunk;
    }
    else if (!this.buffer.endsWith(chunk))
    {
      const joins_without_space = /^[,.;:!?)}\]'’]/.test(chunk) || /[(\[{]$/.test(this.buffer);
      this.buffer += joins_without_space ? chunk : ` ${chunk}`;
    }

    while (true)
    {
      const sentence = this.buffer.match(/^(.+?[.!?])(?:\s+|$)/);
      if (!sentence)
      {
        break;
      }
      this.emit(`${this.prefix}${sentence[1].trim()}`);
      this.buffer = this.buffer.slice(sentence[0].length).trim();
    }

    if (this.timer)
    {
      clearTimeout(this.timer);
    }
    this.timer = setTimeout(() => this.flush(), 1600);
    this.timer.unref?.();
  }

  stop()
  {
    clearTimeout(this.timer);
  }
}
