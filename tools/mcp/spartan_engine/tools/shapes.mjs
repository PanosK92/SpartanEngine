/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// argument shapes shared by more than one group of tools

import { z } from "zod";

export const vector3 = z.array(z.number()).length(3);
export const vector2 = z.array(z.number()).length(2);
export const quaternion = z.array(z.number()).length(4);
export const vector4 = z.array(z.number()).length(4);

export const positive_vector3 = z.array(z.number().positive()).length(3);

export const component_type = z.enum([
  "audio_source",
  "camera",
  "light",
  "physics",
  "render",
  "spline",
  "spline_follower",
  "terrain",
  "volume",
  "script",
  "particle_system",
  "skid_marks",
  "water",
  "traffic",
  "spawn_point",
  "car_reset",
  "text_3d",
  "pedestrians",
  "animator",
  "ragdoll",
  "navigation",
  "race_driver",
  "route_driver",
  "car_service",
  "network_sync",
  "destructible",
]);

export const entity_identity_args = {
  tags: z.array(z.string().min(1)).max(32).optional(),
  semantic_id: z.string().min(1).optional(),
  plan_element: z.string().min(1).optional(),
  semantic_tags: z.array(z.string().min(1)).max(16).optional(),
};
export const transform_space = z.enum(["local", "world"]).optional().describe("local (default) is relative to the parent, world places the entity in world space whatever its parent");

export function safe_asset_name(value)
{
  const safe = String(value ?? "part")
    .toLowerCase()
    .replace(/[^a-z0-9_-]+/g, "_")
    .replace(/^_+|_+$/g, "");
  return safe || "part";
}
