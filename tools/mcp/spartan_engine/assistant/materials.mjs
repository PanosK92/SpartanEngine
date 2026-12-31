/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// materials made in one call, flat, textured or as a palette

import { textured_material_scalars } from "../building_blocks.mjs";
import { material_file_name } from "../world_resources.mjs";
import { register_assistant_asset } from "./resources.mjs";
import { shared } from "./shared.mjs";

function native_material_properties(properties = {})
{
  const values = { ...properties };
  const base_color = properties.base_color ?? properties.color;
  if (Array.isArray(base_color))
  {
    values.color_r = base_color[0];
    values.color_g = base_color[1];
    values.color_b = base_color[2];
    values.color_a = base_color[3] ?? 1;
  }
  if (properties.metallic !== undefined)
  {
    values.metalness = properties.metallic;
  }
  delete values.base_color;
  delete values.color;
  delete values.metallic;
  delete values.emissive;
  delete values.emissive_intensity;
  return Object.entries(values).filter(([, value]) => Number.isFinite(value));
}

export async function set_material_properties(run, path_value, properties)
{
  const updated = [];
  for (const [property, value] of native_material_properties(properties))
  {
    const result = await run.tool("material_set_property", { path: path_value, property, value });
    if (!result.ok)
    {
      return { ...result, updated };
    }
    updated.push(property);
  }
  return { ok: true, path: path_value, updated };
}

// creates the material and the maps it needs in one call, on its own the agent
// makes a flat material and never comes back to texture it
export async function create_textured_material(run, args)
{
  const name = String(args.name ?? "").trim();
  if (!name)
  {
    return { ok: false, error: "name is required" };
  }
  if (!Array.isArray(args.layers) || args.layers.length === 0)
  {
    return {
      ok: true,
      introspection: true,
      required: ["name", "layers"],
      note:
        "layers describe the texture, each layer needs a type such as fill, noise, bricks, spots, scratches, shape or text",
    };
  }

  const material_path = args.material_path ?? args.path ?? material_file_name(name);
  const material = await run.tool("material_create", { path: material_path, name });
  if (!material.ok)
  {
    return material;
  }

  // the engine resolves a bare file name into the mcp materials folder and reports the full path
  // under material.resource.path, the bare name is not addressable afterwards
  const created_path =
    material.material?.resource?.path ?? material.resource?.path ?? material.material?.path ?? material_path;

  // roughness and metalness go into the maps, the scalars stay at 1 because attaching a roughness
  // map resets the scalar to 1 and the shader multiplies the two, a 0.1 scalar over a 0.1 map is
  // a mirror, not a glaze
  const texture = await run.tool(
    "texture_generate",
    {
      name: args.texture_name ?? name,
      path: args.texture_path,
      layers: args.layers,
      width: args.width,
      height: args.height,
      seed: args.seed,
      seamless: args.seamless,
      normal_strength: args.normal_strength,
      normal_bevel: args.normal_bevel,
      base_roughness: args.base_roughness ?? args.roughness,
      base_metalness: args.base_metalness ?? args.metalness,
      library_asset: args.library_asset,
      material_path: created_path,
    },
    60000,
  );
  if (!texture.ok)
  {
    return { ...texture, material_path: created_path };
  }

  // scalars land after the maps, texture attachment rewrites some of them and generation
  // arguments such as width or seed are not material properties and used to fail the whole call
  const scalars = textured_material_scalars(args);
  const properties = await set_material_properties(run, created_path, scalars);
  if (!properties.ok)
  {
    return { ...properties, material_path: created_path, texture };
  }

  const tiling = Number(args.tiling ?? 0);
  return {
    ok: true,
    material_path: created_path,
    texture,
    tiling: tiling > 0 ? tiling : 1,
    applied_properties: properties.updated,
  };
}

export async function create_material_palette(run, args)
{
  const materials = Array.isArray(args.materials) ? args.materials : [];
  if (materials.length === 0)
  {
    return { ok: false, error: "materials must contain at least one material" };
  }

  const created = [];
  for (const material of materials)
  {
    const name = String(material.name ?? "").trim();
    if (!name)
    {
      return { ok: false, error: "every material requires a name", created };
    }
    const material_path = material.path ?? `materials/${name}.material`;
    const result = await run.tool("material_create", { path: material_path, name });
    if (!result.ok)
    {
      return { ...result, created, failed_material: name };
    }
    const configured = await set_material_properties(run, material_path, material);
    if (!configured.ok)
    {
      return { ...configured, created, failed_material: name };
    }
    if (shared.context)
    {
      await register_assistant_asset(
        shared.context,
        "material_create",
        { ...material, path: material_path, source: { properties: material } },
        result,
      );
    }
    created.push({ name, path: material_path });
  }
  return { ok: true, created, created_count: created.length };
}
