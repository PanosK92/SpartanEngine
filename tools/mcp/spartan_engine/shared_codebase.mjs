/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { CodebaseIndex } from "./codebase_index.mjs";
import { engine_root } from "./project_paths.mjs";

let shared_codebase = null;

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
