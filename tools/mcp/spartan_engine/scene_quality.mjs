/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

const feature_aliases = {
  bumps: ["bump", "bumps", "rumble", "suspension", "whoop", "whoops"],
  jumps: ["jump", "jumps", "launch", "takeoff", "landing"],
  slalom_cones: ["slalom", "cone", "cones", "weave"],
  ramps: ["ramp", "ramps", "incline"],
  banked_turn: ["bank", "berm", "turn"],
  braking_lane: ["brake", "braking", "stop"],
  obstacles: ["obstacle", "barrier", "chicane"],
  lighting: ["light", "lamp", "flood"],
};

const water_words = new Set(["water", "sea", "ocean", "pond", "lake"]);

const primitive_mesh_names = new Set([
  "cube",
  "quad",
  "sphere",
  "cylinder",
  "cone",
  "capsule",
  "triangle",
]);

export const prop_quality_profile = Object.freeze({
  min_entities: 0,
  min_renderables: 1,
  min_unique_materials: 0,
  min_advanced_mesh_ratio: null,
  require_light: false,
  min_collision_ratio: null,
  max_duplicate_geometry: null,
  max_repetition_ratio: null,
  max_dominant_geometry_ratio: null,
  max_default_material_ratio: 1,
  use_world_hierarchy: false,
  use_spatial_snapshot: false,
});

const quality_profiles = {
  generic: {
    min_entities: 12,
    min_unique_materials: 3,
    min_advanced_mesh_ratio: 0.12,
  },
  room: {
    min_entities: 10,
    min_unique_materials: 3,
    min_advanced_mesh_ratio: 0.15,
  },
  storefront: {
    min_entities: 18,
    min_unique_materials: 4,
    min_advanced_mesh_ratio: 0.18,
  },
  gas_station: {
    min_entities: 24,
    min_unique_materials: 5,
    min_advanced_mesh_ratio: 0.2,
  },
  airport: {
    min_entities: 32,
    min_unique_materials: 6,
    min_advanced_mesh_ratio: 0.16,
  },
  warehouse: {
    min_entities: 18,
    min_unique_materials: 4,
    min_advanced_mesh_ratio: 0.14,
  },
  road: {
    min_entities: 14,
    min_unique_materials: 3,
    min_advanced_mesh_ratio: 0.08,
  },
  prop: prop_quality_profile,
};

function normalized(value) {
  return String(value ?? "")
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "_")
    .replace(/^_+|_+$/g, "");
}

function rounded(value, precision = 10) {
  return Math.round(Number(value ?? 0) * precision) /
    precision;
}

function geometry_signature(entity) {
  const box = entity.bounding_box;
  if (!box?.min || !box?.max)
  {
    return "";
  }
  return [
    ...(box.min ?? []),
    ...(box.max ?? []),
  ].map((value) => rounded(value)).join(":");
}

function duplicate_geometry(entities) {
  const groups = new Map();
  for (const entity of entities)
  {
    if (!entity.has_render_bounds)
    {
      continue;
    }
    const signature = geometry_signature(entity);
    if (!signature)
    {
      continue;
    }
    const group = groups.get(signature) ?? [];
    group.push(entity);
    groups.set(signature, group);
  }
  const duplicates = [];
  for (const group of groups.values())
  {
    if (group.length < 2)
    {
      continue;
    }
    for (let index = 1; index < group.length; index++)
    {
      duplicates.push({
        entity: {
          id: group[index].id,
          name: group[index].name,
        },
        overlaps: {
          id: group[0].id,
          name: group[0].name,
        },
        bounds: group[index].bounding_box,
      });
    }
  }
  return duplicates;
}

function tag_value(entity, key) {
  const prefix = `${key}=`;
  const tags = Array.isArray(entity?.tags)
    ? entity.tags
    : [];
  return String(
    tags.find((tag) =>
      String(tag).startsWith(prefix),
    ) ?? "",
  ).slice(prefix.length);
}

function box_volume(box) {
  const size = box?.size;
  if (
    !Array.isArray(size) ||
    size.length !== 3
  )
  {
    return 0;
  }
  return Math.max(0, size[0]) *
    Math.max(0, size[1]) *
    Math.max(0, size[2]);
}

function repetition_metrics(spatial_entities, materials) {
  const material_by_id = new Map(
    materials.map((entry) => [
      String(entry.id),
      normalized(entry.mesh),
    ]),
  );
  const groups = new Map();
  let renderable_count = 0;
  for (const entity of spatial_entities)
  {
    if (!entity.bounding_box)
    {
      continue;
    }
    renderable_count++;
    const size = entity.bounding_box.size ?? [];
    const signature = [
      material_by_id.get(String(entity.id)) ?? "",
      ...size.map((value) => rounded(value)),
    ].join(":");
    groups.set(
      signature,
      (groups.get(signature) ?? 0) + 1,
    );
  }
  const largest_group = Math.max(
    0,
    ...groups.values(),
  );
  return {
    repeated_group_count: groups.size,
    largest_repeated_group: largest_group,
    repetition_ratio: renderable_count > 0
      ? largest_group / renderable_count
      : 0,
  };
}

function resolved_quality_options(options) {
  const profile_name = normalized(
    options.profile ??
    options.scene_type,
  );
  const profile =
    quality_profiles[profile_name] ??
    quality_profiles.generic;
  const selected_options = options;
  const planned_min =
    profile_name !== "prop" &&
    Number.isInteger(options.planned_element_count)
    ? Math.ceil(options.planned_element_count * 1.5)
    : 0;
  return {
    required_features: [],
    required_roles: [],
    max_default_material_ratio: 0.2,
    require_light: true,
    max_duplicate_geometry: 0,
    min_collision_ratio: 1,
    max_repetition_ratio: 0.4,
    max_dominant_geometry_ratio: 0.8,
    use_world_hierarchy: true,
    use_spatial_snapshot: true,
    ...profile,
    ...selected_options,
    profile: profile_name || "generic",
    min_entities:
      selected_options.min_entities ??
      Math.max(profile.min_entities, planned_min),
    min_renderables:
      selected_options.min_renderables ??
      profile.min_renderables,
  };
}

async function list_spatial_entities(send_command, id) {
  const entities = [];
  const seen_ids = new Set();
  const page_size = 5000;
  let offset = 0;
  while (offset < 100000)
  {
    const page = await send_command(
      "entity_spatial_snapshot",
      {
        id,
        include_descendants: true,
        limit: page_size,
        offset,
      },
    );
    if (!page.ok)
    {
      return page;
    }
    const page_entities = page.entities ?? [];
    let added = 0;
    for (const entity of page_entities)
    {
      const entity_id = String(entity.id);
      if (seen_ids.has(entity_id))
      {
        continue;
      }
      seen_ids.add(entity_id);
      entities.push(entity);
      added++;
    }
    if (!page.truncated)
    {
      return {
        ...page,
        entities,
        count: entities.length,
        truncated: false,
      };
    }
    if (page_entities.length === 0 || added === 0)
    {
      return {
        ok: false,
        entities,
        error: "spatial snapshot pagination made no progress",
      };
    }
    offset += page_entities.length;
  }
  return {
    ok: false,
    entities,
    truncated: true,
    error: "scene exceeds the 100000 entity quality budget",
  };
}

async function list_all_entities(send_command) {
  const entities = [];
  let offset = 0;
  while (true)
  {
    const page = await send_command(
      "entity_list",
      {
        offset,
        limit: 1000,
      },
    );
    if (!page.ok)
    {
      return page;
    }
    const page_entities = page.entities ?? [];
    const page_count = page.count ?? page_entities.length;
    entities.push(...page_entities);
    offset += page_count;
    if (!page.truncated || page_count === 0)
    {
      return {
        ok: true,
        entities,
      };
    }
  }
}

function hierarchy_entities(all_entities, root_id) {
  const hierarchy_ids = new Set([String(root_id)]);
  let changed = true;
  while (changed)
  {
    changed = false;
    for (const entity of all_entities)
    {
      if (
        entity.parent_id &&
        hierarchy_ids.has(String(entity.parent_id)) &&
        !hierarchy_ids.has(String(entity.id))
      )
      {
        hierarchy_ids.add(String(entity.id));
        changed = true;
      }
    }
  }

  return all_entities.filter((entity) =>
    hierarchy_ids.has(String(entity.id)),
  );
}

function feature_match(feature, names) {
  const aliases = feature_aliases[feature] ?? [normalized(feature)];
  return names.filter((name) => {
    const tokens = new Set(name.split("_").filter(Boolean));
    return aliases.some((alias) =>
      tokens.has(normalized(alias)),
    );
  });
}

export async function audit_scene_quality(
  send_command,
  options = {},
) {
  const {
    id,
    required_features,
    required_roles,
    min_entities,
    min_renderables,
    max_default_material_ratio,
    min_unique_materials,
    min_advanced_mesh_ratio,
    require_light,
    max_duplicate_geometry,
    min_collision_ratio,
    max_repetition_ratio,
    max_dominant_geometry_ratio,
    use_world_hierarchy,
    use_spatial_snapshot,
    profile: quality_profile,
  } = resolved_quality_options(options);
  const is_prop_profile =
    quality_profile === "prop";
  const hierarchy = await send_command("entity_get", { id });
  if (!hierarchy.ok || !hierarchy.entity)
  {
    return {
      ok: false,
      pass: false,
      error: hierarchy.error ?? "quality root was not found",
    };
  }

  const world_entities = use_world_hierarchy
    ? await list_all_entities(send_command)
    : {
        ok: true,
        entities: [hierarchy.entity],
      };
  if (!world_entities.ok)
  {
    return {
      ok: false,
      pass: false,
      error: world_entities.error ?? "entity hierarchy audit failed",
    };
  }

  const material_snapshot = await send_command(
    "entity_render_materials",
    {
      id,
      include_descendants: true,
    },
  );
  if (!material_snapshot.ok)
  {
    return {
      ok: false,
      pass: false,
      error: material_snapshot.error ??
        "material audit failed",
    };
  }
  const spatial_snapshot = use_spatial_snapshot
    ? await list_spatial_entities(
        send_command,
        id,
      )
    : {
        ok: false,
        skipped: true,
        entities: [],
      };

  const entities = hierarchy_entities(
    world_entities.entities,
    id,
  );
  const descendants = entities.filter(
    (entity) => String(entity.id) !== String(id),
  );
  const names = entities.map((entity) =>
    normalized(entity.name),
  );
  const tags = new Set(
    entities.flatMap((entity) =>
      Array.isArray(entity.tags)
        ? entity.tags.map(normalized)
        : [],
    ),
  );
  const materials = Array.isArray(material_snapshot.materials)
    ? material_snapshot.materials
    : [];
  names.push(
    ...materials.map((entry) =>
      normalized(entry.name),
    ),
  );
  const default_material_count = materials.filter(
    (entry) => entry.default_material,
  ).length;
  const default_material_ratio = materials.length > 0
    ? default_material_count / materials.length
    : 1;
  const unique_materials = new Set(
    materials
      .filter((entry) => !entry.default_material)
      .map((entry) => entry.material)
      .filter(Boolean),
  );
  const advanced_mesh_count = materials.filter((entry) => {
    const mesh_name = normalized(entry.mesh);
    return (
      mesh_name &&
      !mesh_name.startsWith("standard_") &&
      !primitive_mesh_names.has(mesh_name)
    );
  }).length;
  const advanced_mesh_ratio = materials.length > 0
    ? advanced_mesh_count / materials.length
    : 0;
  const light_count = entities.filter((entity) =>
    Array.isArray(entity.components) &&
    entity.components.some(
      (component) => normalized(component) === "light",
    ),
  ).length;
  const entity_by_id = new Map(
    entities.map((entity) => [
      String(entity.id),
      entity,
    ]),
  );
  const collision_missing = materials.filter((entry) => {
    const entity = entity_by_id.get(String(entry.id));
    return !entity?.components?.some(
      (component) => normalized(component) === "physics",
    );
  });
  const collision_count =
    materials.length - collision_missing.length;
  const collision_ratio = materials.length > 0
    ? collision_count / materials.length
    : 0;

  const feature_results = required_features.map((feature) => {
    const matches = feature_match(normalized(feature), names);
    if (tags.has(normalized(feature)))
    {
      matches.push(`tag:${normalized(feature)}`);
    }
    return {
      feature: normalized(feature),
      pass: matches.length > 0,
      matches: matches.slice(0, 12),
    };
  });
  const role_results = required_roles.map((role) => ({
    role: normalized(role),
    pass: tags.has(normalized(role)),
  }));
  const duplicates = spatial_snapshot.ok
    ? duplicate_geometry(spatial_snapshot.entities ?? [])
    : [];
  const spatial_entities =
    spatial_snapshot.entities ?? [];
  const spatial_by_id = new Map(
    spatial_entities.map((entity) => [
      String(entity.id),
      entity,
    ]),
  );
  const repetition = repetition_metrics(
    spatial_entities,
    materials,
  );
  const scene_bounds =
    spatial_entities[0]?.subtree_bounding_box;
  const scene_volume = box_volume(scene_bounds);
  const largest_entity_volume = Math.max(
    0,
    ...spatial_entities.map((entity) =>
      box_volume(entity.bounding_box),
    ),
  );
  const dominant_geometry_ratio = scene_volume > 0
    ? largest_entity_volume / scene_volume
    : 0;

  // a flat sheet that is called water but has no Water component
  const fake_water = materials.filter((entry) => {
    const components = entity_by_id.get(String(entry.id))?.components ?? spatial_by_id.get(String(entry.id))?.components ?? [];
    if (components.some((component) => normalized(component) === "water"))
    {
      return false;
    }
    const words = `${normalized(entry.name)}_${normalized(entry.material)}`.split("_");
    if (!words.some((word) => water_words.has(word)) || words.includes("river"))
    {
      return false;
    }
    const size = spatial_by_id.get(String(entry.id))?.bounding_box?.size;
    return size ? Math.min(size[0], size[2]) > 0.2 && size[1] < 0.1 : !is_prop_profile;
  });

  const required_renderables =
    min_renderables ??
    Math.ceil(min_entities * 0.6);
  const checks = [];
  if (!is_prop_profile || min_entities > 0)
  {
    checks.push({
      name: "entity_count",
      pass: descendants.length >= min_entities,
      actual: descendants.length,
      required: min_entities,
    });
  }
  checks.push(
    {
      name: "renderable_detail_count",
      pass: materials.length >= required_renderables,
      actual: materials.length,
      required: required_renderables,
    },
    {
      name: "default_material_ratio",
      pass:
        materials.length > 0 &&
        default_material_ratio <= max_default_material_ratio,
      actual: default_material_ratio,
      required_max: max_default_material_ratio,
    },
  );
  if (!is_prop_profile || min_unique_materials > 0)
  {
    checks.push({
      name: "unique_materials",
      pass: unique_materials.size >= min_unique_materials,
      actual: unique_materials.size,
      required: min_unique_materials,
    });
  }
  if (
    !is_prop_profile ||
    Number.isFinite(min_advanced_mesh_ratio)
  )
  {
    checks.push({
      name: "advanced_mesh_ratio",
      pass: advanced_mesh_ratio >= min_advanced_mesh_ratio,
      actual: advanced_mesh_ratio,
      required: min_advanced_mesh_ratio,
    });
  }
  if (!is_prop_profile || require_light)
  {
    checks.push({
      name: "lighting",
      pass: !require_light || light_count > 0,
      actual: light_count,
      required: require_light ? 1 : 0,
    });
  }
  if (
    !is_prop_profile ||
    Number.isFinite(min_collision_ratio)
  )
  {
    checks.push({
      name: "collision_coverage",
      pass:
        materials.length > 0 &&
        collision_ratio >= min_collision_ratio,
      actual: collision_ratio,
      required: min_collision_ratio,
      missing: collision_missing.slice(0, 64).map(
        (entry) => ({
          id: entry.id,
          name: entry.name,
          mesh: entry.mesh,
        }),
      ),
    });
  }
  if (
    !is_prop_profile ||
    Number.isFinite(max_duplicate_geometry)
  )
  {
    checks.push({
      name: "duplicate_geometry",
      pass:
        spatial_snapshot.ok &&
        !spatial_snapshot.truncated &&
        duplicates.length <= max_duplicate_geometry,
      actual: duplicates.length,
      required_max: max_duplicate_geometry,
    });
  }
  if (
    !is_prop_profile ||
    Number.isFinite(max_repetition_ratio)
  )
  {
    checks.push({
      name: "repetition_ratio",
      pass:
        materials.length < 8 ||
        repetition.repetition_ratio <=
          max_repetition_ratio,
      actual: repetition.repetition_ratio,
      required_max: max_repetition_ratio,
      largest_group:
        repetition.largest_repeated_group,
    });
  }
  if (
    !is_prop_profile ||
    Number.isFinite(max_dominant_geometry_ratio)
  )
  {
    checks.push({
      name: "dominant_geometry_ratio",
      pass:
        scene_volume > 0 &&
        dominant_geometry_ratio <=
          max_dominant_geometry_ratio,
      actual: dominant_geometry_ratio,
      required_max: max_dominant_geometry_ratio,
    });
  }
  if (fake_water.length > 0)
  {
    checks.push({
      name: "fake_water",
      pass: false,
      actual: fake_water.length,
      required_max: 0,
      entities: fake_water.slice(0, 64).map((entry) => ({ id: entry.id, name: entry.name, material: entry.material })),
    });
  }
  checks.push(
    ...feature_results.map((entry) => ({
      name: `feature_${entry.feature}`,
      pass: entry.pass,
      matches: entry.matches,
      required: 1,
    })),
    ...role_results.map((entry) => ({
      name: `role_${entry.role}`,
      pass: entry.pass,
      required: 1,
    })),
  );
  const failed_checks = checks.filter((check) => !check.pass);
  const default_material_semantic_ids = materials
    .filter((entry) => entry.default_material)
    .map((entry) =>
      tag_value(
        spatial_by_id.get(String(entry.id)),
        "semantic_id",
      ),
    )
    .filter(Boolean);
  const collision_semantic_ids = collision_missing
    .map((entry) =>
      tag_value(
        spatial_by_id.get(String(entry.id)),
        "semantic_id",
      ),
    )
    .filter(Boolean);
  const issues = failed_checks.flatMap((check) => {
    if (
      check.name === "duplicate_geometry" &&
      duplicates.length > 0
    )
    {
      return duplicates.map((duplicate) => ({
        severity: "error",
        code: "duplicate_geometry",
        message: "near identical generated geometry overlaps",
        semantic_ids: [
          tag_value(
            spatial_by_id.get(
              String(duplicate.entity.id),
            ),
            "semantic_id",
          ),
          tag_value(
            spatial_by_id.get(
              String(duplicate.overlaps.id),
            ),
            "semantic_id",
          ),
        ].filter(Boolean),
        evidence: duplicate,
      }));
    }
    return [{
      severity: "error",
      code: check.name,
      message: `quality check ${check.name} failed`,
      semantic_ids:
        check.name === "default_material_ratio"
          ? default_material_semantic_ids
          : check.name === "collision_coverage"
            ? collision_semantic_ids
            : [],
      evidence: check,
    }];
  });
  const score = checks.length > 0
    ? Math.round(
        (
          checks.length -
          failed_checks.length
        ) /
        checks.length *
        100
      )
    : 0;

  return {
    ok: true,
    pass: failed_checks.length === 0,
    score,
    root: {
      id: hierarchy.entity.id,
      name: hierarchy.entity.name,
    },
    metrics: {
      entity_count: descendants.length,
      renderable_count: materials.length,
      default_material_count,
      default_material_ratio,
      unique_materials: [...unique_materials],
      advanced_mesh_count,
      advanced_mesh_ratio,
      light_count,
      collision_count,
      collision_missing_count: collision_missing.length,
      collision_ratio,
      duplicate_geometry_count: duplicates.length,
      duplicate_geometry: duplicates.slice(0, 32),
      semantic_tags: [...tags],
      spatial_snapshot_complete:
        spatial_snapshot.ok &&
        !spatial_snapshot.truncated,
      repetition,
      scene_bounds,
      dominant_geometry_ratio,
    },
    feature_results,
    role_results,
    checks,
    failed_checks,
    issues,
    recommendations: failed_checks.map((check) => {
      if (check.name === "fake_water")
      {
        return "delete the flat sheets and make the water with entity_create_water";
      }
      if (check.name === "default_material_ratio")
      {
        return "create a semantic palette and replace default materials";
      }
      if (check.name === "unique_materials")
      {
        return "use at least three coordinated semantic materials";
      }
      if (check.name === "advanced_mesh_ratio")
      {
        return "replace repeated primitives with generated or compound geometry";
      }
      if (check.name === "lighting")
      {
        return "add at least one calibrated light under the root";
      }
      if (check.name === "duplicate_geometry")
      {
        return "remove duplicate shells and overlapping generated siblings";
      }
      if (check.name === "repetition_ratio")
      {
        return "vary repeated silhouettes, grouped details, orientation, or restrained material accents";
      }
      if (check.name === "dominant_geometry_ratio")
      {
        return "break the scene into purposeful structural and functional forms instead of one dominant shell";
      }
      if (check.name === "collision_coverage")
      {
        return "add a static convex compatible physics collider to every render component";
      }
      if (check.name.startsWith("role_"))
      {
        return `tag geometry with semantic role ${check.name.slice(5)}`;
      }
      if (check.name.startsWith("feature_"))
      {
        return `add and descriptively name ${check.name.slice(8)}`;
      }
      return "add more purposeful scene detail";
    }),
  };
}
