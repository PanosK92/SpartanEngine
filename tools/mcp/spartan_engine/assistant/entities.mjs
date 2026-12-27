/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// entity helpers the engine has no single command for

// entity_get returns child ids only, agents building an asset keep asking for the parts by name
// so this expands one level of children into id, name, components and local transform
export async function list_entity_children(run, args)
{
  const parent = await run.tool(
    "entity_get",
    { id: args.id ?? args.entity_id ?? args.parent_id, name: args.name ?? args.entity ?? args.parent },
  );
  if (!parent.ok)
  {
    return parent;
  }
  const ids = Array.isArray(parent.entity?.children) ? parent.entity.children : [];
  const limit = Math.min(Math.max(Number(args.limit ?? 64), 1), 256);
  const children = [];
  for (const id of ids.slice(0, limit))
  {
    const child = await run.tool("entity_get", { id });
    if (!child.ok || !child.entity)
    {
      continue;
    }
    const entity = child.entity;
    children.push({
      id: entity.id,
      name: entity.name,
      active: entity.active,
      components: entity.components,
      position_local: entity.position_local,
      rotation_euler_local: entity.rotation_euler_local,
      scale_local: entity.scale_local,
      child_count: Array.isArray(entity.children) ? entity.children.length : 0,
    });
  }
  return {
    ok: true,
    parent: { id: parent.entity.id, name: parent.entity.name },
    count: children.length,
    total: ids.length,
    truncated: ids.length > limit,
    children,
  };
}

export async function delete_entity_batch(run, args)
{
  const ids = Array.isArray(args.ids) ? args.ids : [];
  const deleted = [];
  for (const id of ids)
  {
    const result = await run.tool("entity_delete", { id });
    if (!result.ok)
    {
      return { ...result, deleted, failed_id: id };
    }
    deleted.push(String(id));
  }
  return { ok: true, deleted, deleted_count: deleted.length };
}

export async function calibrate_lights(run, args)
{
  const found = await run.tool("entity_find_by_component", { type: "light", limit: args.limit ?? 1000 });
  if (!found.ok)
  {
    return found;
  }

  const updated = [];
  const parent_id = args.parent_id ?? args.root_id;
  for (const entity of found.entities ?? [])
  {
    if (parent_id && String(entity.id) !== String(parent_id))
    {
      let ancestor_id = entity.parent_id;
      let belongs_to_parent = false;
      for (let depth = 0; ancestor_id && depth < 64; depth++)
      {
        if (String(ancestor_id) === String(parent_id))
        {
          belongs_to_parent = true;
          break;
        }
        const ancestor = await run.tool("entity_get", { id: ancestor_id });
        if (!ancestor.ok)
        {
          break;
        }
        ancestor_id = ancestor.entity?.parent_id;
      }
      if (!belongs_to_parent)
      {
        continue;
      }
    }
    const component = await run.tool("component_get", { id: entity.id, type: "light" });
    if (!component.ok)
    {
      continue;
    }
    const type = component.component?.properties?.light_type ?? "point";
    const directional = type === "directional";
    const area = type === "area";
    const intensity = directional ? 120000 : area ? 12000 : 8500;
    const range = directional ? undefined : area ? 40 : 35;
    const items = [
      ["intensity", intensity],
      ["shadows", true],
      ["draw_distance", directional ? 200 : 80],
      ["shadow_distance", directional ? 150 : 60],
    ];
    if (range !== undefined)
    {
      items.push(["range", range]);
    }
    const mapped = { id: entity.id, type: "light", count: items.length };
    for (let index = 0; index < items.length; index++)
    {
      mapped[`property_${index}`] = items[index][0];
      mapped[`value_${index}`] = items[index][1];
    }
    const result = await run.tool("component_set_batch", mapped);
    if (result.ok)
    {
      updated.push(entity.id);
    }
  }
  return { ok: true, updated_count: updated.length, updated };
}

export function map_batch_items(items, defaults = {}, type_key = "primitive_type")
{
  const mapped = { count: items.length };
  for (let index = 0; index < items.length; index++)
  {
    const item = { ...defaults, ...items[index] };
    if (item.type && !item[type_key])
    {
      item[type_key] = item.type;
    }
    if (item.collision !== undefined)
    {
      item.with_physics = item.collision !== false;
    }
    delete item.type;
    delete item.collision;
    for (const [key, value] of Object.entries(item))
    {
      if (value !== undefined && value !== null)
      {
        mapped[`item_${index}_${key}`] = value;
      }
    }
  }
  return mapped;
}
