/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// generated geometry

import { bind_generated_mesh, create_compound, generate_mesh, generate_mesh_batch } from "../meshes.mjs";
import { register_assistant_asset } from "../resources.mjs";

// an answer ends the command, undefined hands it on to the engine as it is
export const mesh_commands = {
  async mesh_generate({ run, args })
  {
    return generate_mesh(run, args);
  },

  async mesh_generate_batch({ run, args })
  {
    return generate_mesh_batch(run, args);
  },

  async mesh_raw_create({ context, run, command, args })
  {
    const result = await run.tool(command, args, 60000);
    return register_assistant_asset(context, command, args, result);
  },

  async mesh_physics_bind({ run, args })
  {
    return bind_generated_mesh(run, args);
  },

  async compound_create({ run, args })
  {
    return create_compound(run, args);
  },
};
