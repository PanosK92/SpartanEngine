/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import path from "node:path";
import { CodebaseIndex } from "./codebase_index.mjs";
import { engine_root, project_root } from "./project_paths.mjs";

let shared_codebase = null;

export function get_project_root() {
  return project_root;
}

export async function resolve_readable_path(file_path)
{
  const raw = String(file_path ?? "").trim();
  return raw ? path.resolve(project_root, raw) : "";
}

export function get_shared_codebase({ eager = false } = {})
{
  if (!shared_codebase)
  {
    shared_codebase = new CodebaseIndex(engine_root);
  }

  if (eager && !shared_codebase.ready && !shared_codebase.indexing)
  {
    void shared_codebase.ensure().catch((error) =>
    {
      console.error(`spartan codebase indexing failed: ${error.message}`);
    });
  }

  return shared_codebase;
}
