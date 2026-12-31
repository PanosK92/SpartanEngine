/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// everything the agent is told

import path from "node:path";
import { reuse_prompt_lines } from "../asset_reuse.mjs";
import { is_scene_stage_request } from "../intent_router.mjs";
import { scene_quality_prompt_lines } from "../scene_quality.mjs";
import { safe_json } from "./text.mjs";

// a car or a hero reference cannot be built in four minutes, the old wall clock stopped the run after a
// first massing piece and the finalizer then saved whatever scene object matched the name
export function focused_asset_time_budget_ms(prompt, has_images)
{
  const override = process.env.SPARTAN_FOCUSED_ASSET_MAX_MS;
  if (override)
  {
    return Number.parseInt(override, 10);
  }
  const budget = asset_detail_budget(prompt);
  const vehicle =
    /\b(?:car|cars|vehicle|vehicles|bike|motorcycle|truck|plane|helicopter|ship|boat|ferrari|porsche)\b/i
      .test(String(prompt ?? ""));
  if (budget.tier === "hero" || has_images || vehicle)
  {
    return 900000;
  }
  return 360000;
}

function prompt_is_vehicle(prompt)
{
  return (
    /\b(?:car|cars|vehicle|vehicles|bike|motorcycle|truck|van|bus|ferrari|porsche|testarossa|coupe|sedan|supercar)\b/i
      .test(String(prompt ?? ""))
  );
}

export function authored_part_count(entity)
{
  const children = entity?.children;
  if (!Array.isArray(children))
  {
    return 0;
  }
  return children.length;
}

export function asset_build_is_incomplete(entity, prompt)
{
  const parts = authored_part_count(entity);
  if (prompt_is_vehicle(prompt))
  {
    return parts < 8;
  }
  return parts < 3;
}

export function incomplete_asset_continue_prompt(prompt, root_id, entity)
{
  const parts = authored_part_count(entity);
  return [
    `Continue the existing asset root id ${root_id}. Do not create a second root and do not start over.`,
    `The previous window ended with ${parts} authored parts. That is not a finished asset.`,
    "Stop probing mesh_generate. Use a loft for the body: path_points along the length, one loft_profiles cross section per station, identical point counts. Parent every part to this root.",
    "A car still needs four wheels, glass, lights, and body volumes that match the reference photo. A hull alone is a fail.",
    "Do not call prefab_save, world_asset_register, scene_visual_review, screenshot_take, or mesh_doctor_screenshot.",
    `Original request: ${prompt}`,
  ].join("\n");
}

// blockout is the only remaining authored-scope reduction. every other request is unbounded
export function asset_detail_budget(prompt)
{
  const value = String(prompt ?? "").toLowerCase();

  if (
    /\b(?:blockout|block[\s-]?out|greybox|grey[\s-]?box|proxy|placeholder|stand[\s-]?in|low[\s-]?poly|rough|simple|basic|minimal)\b/
      .test(value)
  )
  {
    return { tier: "blockout" };
  }
  const explicitly_hero =
    /\bhero[\s-]+(?:asset|prop|quality)\b/.test(value) &&
    !/\b(?:not|no|non)[\s-]+(?:a[\s-]+)?hero[\s-]+(?:asset|prop|quality)\b/.test(value);
  if (explicitly_hero)
  {
    return { tier: "hero" };
  }
  return { tier: "unbounded" };
}

function focused_asset_quality_prompt_lines(prompt, reference_images = [])
{
  const budget = asset_detail_budget(prompt);
  const has_reference = reference_images.length > 0;
  const tier_line =
    budget.tier === "blockout"
      ? "This request asked for a blockout, so build the massing and proportions only and stop there."
      : budget.tier === "hero"
        ? "This request asked for a hero asset. Build the real object at the resolution the reference and the request need."
        : "There is no part, material, or triangle cap. Split every surface that needs its own shape or material, and keep constructing until the object is complete.";

  return [
    "Focused asset quality standard:",
    "Everything you build here is a real-time asset for a video game. Assume it has to render in a frame alongside hundreds of others, from a normal viewing distance. It is not for a render, a film, a turntable, or a portfolio piece.",
    tier_line,
    "There is no authored-part cap, no material cap, and no triangle cap. Create as many parts, components and materials as the object needs. Do not stop because a count feels high.",
    "Spend triangles on curvature and on parts a stranger uses to name the object. A dense tessellation of a boxy 8-point loft is still a box. Hero bodies use 24 to 64 profile points and 12 to 32 distinct stations, each station a different cross section.",
    "Model characteristic construction as geometry: body volumes, wheel arches, glass as thin shells, light housings, mirrors, and signature intakes or strakes. Do not model fasteners, screws, screw recesses, ports, sockets, connectors, cables, embossed text, regulatory markings, badges, or logos. Those belong in textures.",
    "Do not model anything the object hides from the viewer. A television, a wardrobe or a fridge stands against a wall, so its back is a flat panel with a material on it. A cabinet has no interior unless it opens. Nothing has internal components. If a surface is never seen in normal use, it is one quad.",
    "Infer the ordinary real-world construction, proportions, silhouette transitions, wall thickness, joins, rims, bevels, and material boundaries that make the object recognizable and credible. The user should not need to enumerate standard object anatomy.",
    "Build the primary form first, then every secondary part, component and material the object needs. Fasteners, print and wear still belong in textures.",
    "Do not approximate a continuous manufactured or organic surface by visibly stacking cylinders, boxes, spheres, cones, or capsules. Use mesh_generate, variable lofts, sweeps, profiles, shells, bends, tapers, or mesh_raw_create to produce continuous curved transitions with enough radial and longitudinal resolution for a clean solid silhouette.",
    "Primitives are acceptable only for hidden construction, genuinely primitive parts, or an explicitly requested blockout. If several visible primitive sections merely trace one continuous outline, replace them with one coherent generated surface.",
    "Do not spend the construction window probing mesh_generate argument names. A loft that works is: shape loft, path_points as world stations along the length, loft_profiles as one closed x,y cross section per station, same point count on every profile. Wheels are shape torus with mirror_axis z. Glass is a thin loft or extruded_profile, not a box.",
    "A car is unfinished until it has a body with changing cross sections, four wheels in arches, glass openings, light housings, and the signature side treatment. A single hull, wedge, or blob is a failed build even if it is painted.",
    "Use physically plausible dimensions and thickness. Avoid coplanar overlaps, open shells, abrupt radius jumps, floating trim, z-fighting, and decorative parts that do not follow the parent surface.",
    "For transparent materials, model the actual outer and inner surfaces or a valid shell and preserve believable thickness at rims and openings. Do not rely on transparency to imply missing geometry.",
    "Build only the reusable object under its prepared root. Do not surround it with a ground pad, route, display structure, studio set, or review lights unless the user explicitly requests those as part of the asset.",
    ...(has_reference
      ? [
          "Attached reference images are the acceptance test. A stranger looking at Mesh Doctor must name the same object as the photo. A wedge, slab, formula 1 tub, or generic hull is a failed build, even if it has paint.",
          "Do not substitute a library asset or a simpler vehicle for the photographed object. Model this specific object, including wheels, glass openings, light housings, and body volumes that match the photo.",
          "Keep constructing until the silhouette and the signature parts match. A painted wedge is not done.",
        ]
      : [
          "Use one construction pass. Build the current asset completely, then stop authoring. There are no automatic correction, polish, comparison, or alternate passes.",
        ]),
    "Do not call prefab_save, world_asset_register, scene_visual_review, screenshot_take, or mesh_doctor_screenshot. The run finalizer performs one game-ready pass, one final prefab save, one current-asset catalog registration, and one perspective Mesh Doctor screenshot review.",
    "Saving the prefab merges every part that shares a material into one mesh, so splitting a surface off for a genuine material change is cheap. Split as often as the object needs distinct materials or construction.",
    "Never generate the same part twice. Before adding a part, check whether you already made it. A regenerated duplicate leaves two copies of the same geometry in the asset.",
    "Author repetition as one mesh instead of one mesh per copy. When the same shape repeats in the same material, generate it once with the array and mirror modifiers on that mesh_generate call: radial_count with radial_axis, radial_radius and radial_step_degrees for spokes, castors, legs, bolts, flutes and anything arranged around an axis; linear_count with linear_step for slats, ribs, treads, rungs and rows; mirror_axis with mirror_plane and mirror_copy true for a symmetric pair such as two armrests. A five-spoke base is one call, not five. This is identical geometry at a fraction of the parts, so prefer it over generating each copy separately.",
    "Give a part its own entity whenever it needs its own material or its own geometry. Keep a collider, light, or sound on the functional entity it belongs to rather than on a part that exists only to be drawn.",
    "Assemble the asset as you go, one part at a time. The prepared root already exists and is previewing, so every part you make is joined to the asset the moment you make it: generate the part, parent it to the root, give it its material, and place it against the parts that are already there. Do not author a batch of loose meshes and materials with the intention of assembling them later.",
    "Work outward from the part that fixes the asset's scale and orientation, usually the primary body or the base, because every later part is positioned against what is already standing. Finish and place each part before starting the next one.",
    ...(has_reference
      ? [
          "Do not rotate the main viewport or capture it while constructing. The run will screenshot Mesh Doctor and send it back to you if the result still does not match the photo.",
        ]
      : [
          "Do not rotate or screenshot while constructing. Finish the current asset in one pass and leave finalization and review to the run finalizer.",
        ]),
    "The Mesh Doctor preview follows the root live, so the asset is visible as it grows. Never activate the workspace root or move it into the scene to look at it, and never capture the main viewport for this. Preview and screenshot through Mesh Doctor.",
    ...(budget.tier === "blockout"
      ? [
          "For this blockout, stop after the construction pass. The run finalizer performs the single perspective review.",
        ]
      : []),
  ];
}

export function visual_match_prompt(prompt, root_id, pass)
{
  return [
    `Visual match pass ${pass} of 2.`,
    `Keep editing the existing asset root id ${root_id}. Do not create a second root and do not start over.`,
    "The last attached image is the current Mesh Doctor screenshot. The other attached images are the reference.",
    "If a stranger cannot name the same object from the screenshot as from the reference, the build has failed so far.",
    "A wedge, slab, formula 1 tub, display pad, or generic car hull is a fail. Missing wheels, missing glass, or the wrong body proportions is a fail. Paint on a blob is still a fail.",
    "Replace wrong parts. Add the missing wheels, glass, body volumes, and silhouette features from the photo. Keep constructing.",
    "Do not call prefab_save, world_asset_register, scene_visual_review, screenshot_take, or mesh_doctor_screenshot.",
    `Original request: ${prompt}`,
  ].join("\n");
}

function asset_revision_prompt_lines(revision)
{
  const aspects = revision.aspects ?? [];

  if (!revision.root_id)
  {
    return [
      `This request continues work on an asset that already exists. It is not a request for a new asset. The name in the request, "${revision.hint}", matches several library assets equally well: ${revision.ambiguous.join(", ")}.`,
      "Inspect each match and ask the user which registered asset to copy into a revision candidate. Do not load or mutate any match.",
      "If you genuinely cannot tell which one is meant, change nothing and ask which asset to use. Do not build a duplicate or revise all matches.",
      "Once chosen, a new run must create a copy-on-write candidate before making changes.",
    ];
  }

  const lines = [
    "This request continues work on an asset that already exists. It is not a request for a new asset.",
    `A copy-on-write candidate is loaded and previewing in Mesh Doctor as entity id ${revision.root_id} named ${revision.root_name}, copied from ${revision.source}. Work only on that candidate root. Do not create a second root, and do not delete and rebuild the asset from scratch.`,
    "The registered asset is read only during this run. Use the exact candidate mesh, material, and texture paths returned by inspection. Never address a resource by display name because that can resolve the registered resource instead of the candidate copy.",
    "Change only what the request asks for, and leave the rest of the asset exactly as it is. Everything you find already there was deliberate. If a requested change forces a neighbouring part to change with it, change that part too and say so, but do not take the opportunity to redesign anything else.",
    "Start by reading what is there before changing it. entity_get on the root with descendants, entity_render_materials for the material on each part, mesh_raw_get when you need the actual geometry of a part, and material_get for the properties and texture slots you are about to alter. A change made without reading the current value first is a guess.",
    "Prefer the narrowest tool that expresses the change. A property is material_set_property. A map is texture_generate plus material_set_texture. A dimension or profile is a regenerated part via mesh_generate for that part alone. Rebuild a part only when its geometry itself has to differ.",
  ];

  if (aspects.includes("geometry"))
  {
    lines.push(
      "The geometry has to change. Identify the specific parts involved, keep the rest of the hierarchy and every material assignment intact, and preserve the proportions and detail that were not mentioned. When you replace a part, give it the same name and the same material as the part it replaces so the asset stays consistent.",
    );
  }
  if (aspects.includes("material"))
  {
    lines.push(
      "A material has to change. Edit the existing material with material_set_property rather than creating a replacement, so every part already using it stays in step. Create a new material only when the request is asking for one part to stop matching the others.",
    );
  }
  if (aspects.includes("texture"))
  {
    lines.push(
      "A texture has to change. Regenerate the affected map with texture_generate using layers and overwrite its existing texture path. Keep the resolution, tiling and seamless setting unless the request is about those, then reattach it to the same material slot. Do not create a replacement material, a differently named texture set, or an alternate prefab. A label or decal stays non-seamless with alpha.",
    );
  }

  lines.push(
    `Keep the same catalog asset id ${revision.asset_id}. Do not register it yourself. The run finalizer saves one persistent candidate and leaves the registered asset untouched.`,
    "After the candidate is ready, stop. Only the user can have it applied or discarded, with a message that says so.",
    `Asset being revised: ${safe_json(
      {
        asset_id: revision.asset_id,
        name: revision.asset_name,
        type: revision.asset_type,
        aliases: revision.aliases,
        tags: revision.tags,
        constraints: revision.constraints,
        root_id: revision.root_id,
        parts: revision.parts,
      },
      6000,
    )}`,
  );

  if ((revision.alternatives ?? []).length > 0)
  {
    lines.push(
      `The request matched this asset best, but the library also holds ${revision.alternatives.join(", ")}. If the loaded asset is clearly wrong, stop and name the better match instead of revising the wrong asset.`,
    );
  }

  return lines;
}

function task_kind_prompt_lines(intent, prompt, revision)
{
  if (revision || intent?.kind === "asset_revise")
  {
    return [
      "TASK KIND: library asset revision.",
      "This is not a new asset and not a scene command. Edit only the loaded candidate in Mesh Doctor.",
    ];
  }
  if (intent?.kind === "focused_asset")
  {
    return [
      "TASK KIND: focused library asset creation.",
      "Author one reusable object in Mesh Doctor. Do not blockout a scene, do not dress a set around the object, and do not treat this as an engine command.",
    ];
  }
  if (intent?.kind === "city_develop")
  {
    return [
      "TASK KIND: city layout command.",
      "Edit the live world. Do not open Mesh Doctor. Do not create a library prefab for this request.",
    ];
  }
  if (intent?.greybox || is_scene_stage_request(prompt))
  {
    return [
      "TASK KIND: live scene greybox command.",
      "This is not asset creation. Do not open Mesh Doctor. Do not register a library prefab. Do not generate hero meshes or material sets.",
      "Greybox in the current world with entity_create_primitive_batch and entity_create_light. Massing and proportions only. Stop when the volumes read.",
    ];
  }
  if (intent?.kind === "scene_rebuild" || intent?.live_scene_action)
  {
    return [
      "TASK KIND: live scene construction.",
      "Build in the current world. This is not a focused Mesh Doctor library asset.",
    ];
  }
  return [
    "TASK KIND: engine command.",
    "Do the requested action with the matching Spartan tool. Do not start asset creation or a scene rebuild unless the request clearly asks for one.",
  ];
}

export function build_prompt(
  prompt,
  snapshot,
  intent = null,
  prepared_plan = null,
  prepared_assets = [],
  brief = "",
  reuse_plan = null,
  revision = null,
  prepared_root = null,
  reference_images = [],
)
{
  const lines = [
    "You are controlling Spartan Engine through the spartan_engine MCP tools.",
    ...task_kind_prompt_lines(intent, prompt, revision),
    "Use the spartan_engine_command custom tool as the primary live-engine bridge. Pass the native tool name in command and its arguments object in arguments.",
    "The spartan_engine_command tool handles both native and composite scene commands. Do not use shell commands or source-code tools for live scene work.",
    "For engine-control requests, use Spartan MCP tools first and group repetitive calls without sacrificing completeness or visual quality.",
    "For source-code questions, use search_codebase first, then read_source_file for focused line ranges.",
    "Use search_capabilities and get_capability_details when you are unsure which engine tool or resource to use.",
    "Use spartan_status when you need to know whether the MCP bridge, engine, or codebase index is ready.",
    "Use debug_log_read when diagnosing what commands the assistant sent to the engine and what came back.",
    "Use context_snapshot and entity_resolve instead of multiple separate read calls.",
    "Use camera_snapshot before camera-relative placement such as in front of camera, beside camera, or from camera.",
    "Use world_raycast for ground or surface-relative placement instead of assuming y=0 when precision matters.",
    "Use entity_create_light for every light. Never hand-roll lights with entity_create_empty + entity_add_component light + component_set; that path leaves weak invisible lights.",
    "Do not use execute_lua for API discovery, pairs/next probing, method listing, or exploratory scripts. Those crash or hang the engine.",
    "Prefer entity_create_primitive_batch over execute_lua for repeated primitives. Use execute_lua only when a native batch tool cannot express the edit, and then only with one focused script that uses known bindings.",
    "When an engine or tool bug, a missing tool, or an awkward workflow gets in your way, report it with advice_to_maintainers_append {kind: bug or ux, note}. It is a list of fixes for the maintainers, not a place for lessons.",
    "Do not reveal hidden chain of thought. Report only brief progress, blockers, and final results.",
  ];

  const focused_asset = Boolean(revision) || intent?.kind === "focused_asset";
  const greybox = Boolean(intent?.greybox) || is_scene_stage_request(prompt);
  if (focused_asset)
  {
    lines.push(...focused_asset_quality_prompt_lines(prompt, reference_images));
    lines.push(
      "For a focused single-asset request, build one current asset in isolation. There is no part, material, or triangle cap. Create every part and material the object needs.",
      "Begin editing the prepared asset root immediately. Do not spend multiple minutes narrating, repeating lookups, or redesigning the prepared baseline before the first mutation.",
      "Never move or capture the main scene viewport. The run finalizer performs the one Mesh Doctor review.",
      "Texture every material that represents a real surface. Use material_textured_create so the material and its color, roughness, normal and packed maps are made together. Its roughness and metalness go into the maps; for glaze, varnish, paint or lacquer also pass clearcoat 1, clearcoat_roughness 0.04 and ior 1.5 on the same call. It returns the resolved material_path, use that path afterwards.",
      "Closed 2d profiles (curved_profile, loft, extruded_profile) are implicitly closed and any scale is fine, list the points once counter clockwise. A rejection names the exact problem, fix that instead of rescaling.",
      "For entity_add_component pass exactly id and a valid component type, for example {id, type: \"physics\"}; call component_types when the exact type is unknown.",
      "For material commands, pass the .material resource path returned by material creation or inspection as path, never an entity id or display name.",
      "material_set_texture requires {path, texture_type, texture_path}; slot is optional.",
    );
    if (prepared_root?.id && !revision)
    {
      lines.push(
        `The focused asset root already exists as entity id ${prepared_root.id}, named ${prepared_root.name}, with prefab path ${prepared_root.prefab_path}. Use this exact root.`,
        "This root is a new empty authoring workspace. Do not attach it to, replace, or save any existing scene entity whose name merely contains the subject.",
        "Do not call entity_find or entity_create_empty for the prepared root. Its prefab is intentionally not saved while empty; progress saving starts after the first successful part-changing command.",
        "Your first mutation must be mesh_generate or another direct geometry creation command for the primary form, parented to the prepared root. Do not mutate the root merely to begin.",
      );
    }
  }
  else if (greybox)
  {
    lines.push(
      "entity_create_light fully initializes intensity, range, angle, area size, shadows, and distances. Visible blockout defaults are point/spot 8500, area 12000, directional 120000.",
      "Do not pass tiny intensities like 25-100. If you omit intensity, the tool calibrates it.",
      "Parent new volumes under the resolved scene root or the current selection. Do not create a library prefab or open Mesh Doctor.",
    );
  }
  else if (intent?.kind === "scene_rebuild" || intent?.live_scene_action)
  {
    lines.push(
      "For every new build, design directly from the current request and prepared context. Do not search for persisted layouts, build definitions, or prior generated instructions.",
      "Before you build any recognisable object, ask the library for it first. Call world_asset_search with the plain object name, then with semantic aliases, tags, dimensions, style, and material constraints.",
      "For an environment build, reuse current library assets where they fit.",
      "Every MCP scratch resource lands in cache/mcp/blockout. When a world is saved, any referenced MCP asset is promoted into the world's own asset folders.",
      "Use primitive-only single-area construction only when the user explicitly asks for a greybox. Normal environments require semantic planning, generated or compound geometry, materials, calibrated lighting, and correction audits.",
      ...scene_quality_prompt_lines(prompt, intent),
    );
    lines.push(
      "Work through these internal stages in order and finish each stage before moving on:",
      "1 layout, establish zones, circulation, entrances, service access, and primary spatial hierarchy",
      "2 structure, create supported architectural massing and functional boundaries at credible metric scale",
      "3 function, add the objects and clearances that explain how the requested place is actually used",
      "4 finish, replace primitive-looking silhouettes where useful, apply coordinated materials, details, wear, and calibrated lighting",
      "5 verify, run layout and quality audits, inspect deliberate views, make targeted corrections, and recheck",
      "Do not create decorative clutter until circulation, structure, and functional placement are coherent.",
      "Do not use identical geometry for every repeated object. Reuse meshes where appropriate, but vary transforms, grouped details, or material accents without breaking function.",
    );
    if (prepared_plan?.plan)
    {
      lines.push(
        "A validated internal baseline plan has already been prepared. Before geometry, expand or revise it with request-specific functions, zones, relationships, and details that the baseline template missed, then keep the resulting plan as the spatial contract.",
        `Prepared plan: ${safe_json(prepared_plan.plan, 7000)}`,
      );
    }
    if (prepared_assets.length > 0)
    {
      lines.push(
        "Reusable asset matches were searched before this run. Reuse suitable entries with world_asset_load; inspect or improve only when their constraints do not fit.",
        `Prepared asset matches: ${safe_json(prepared_assets, 5000)}`,
      );
    }
  }

  if (intent?.target_name && !revision && !focused_asset)
  {
    lines.push(`Resolved parent entity name from the request: ${intent.target_name}. Call entity_find with exact matching first. If several entities share the name, use the first root-level match by id and never call entity_resolve by ambiguous name. Create the root with entity_create_empty only when no exact match exists, then parent all planned environment content under that entity id.`);
  }
  if (intent?.kind === "city_develop")
  {
    lines.push("This is a city-planning request. If the user wants districts/areas/blockout, use city_blockout or district_blockout first. If they want roads, plan an arterial that skirts large footprints and spur to edges — never a triangle through centers. Massing and roads can be separate passes.");
    if (Array.isArray(intent.landmarks) && intent.landmarks.length > 0)
    {
      lines.push(`Landmarks mentioned in the prompt: ${intent.landmarks.join(", ")}. Prefer these, but still scan world_landmarks and use their bounding boxes for edge approaches.`);
    }
  }
  if (!focused_asset && !greybox && (intent?.kind === "scene_rebuild" || intent?.live_scene_action))
  {
    lines.push("This is a live scene construction request. Build a finished, visually reviewed scene under the requested parent. Do not search source code and do not invent Lua APIs.");
  }

  lines.push("Engine state snapshot:", JSON.stringify(snapshot), "", "User request:", prompt);

  if (reference_images.length > 0)
  {
    const names = reference_images.map((file_path) => path.basename(file_path));
    lines.push(
      "",
      `${reference_images.length} reference image${reference_images.length === 1 ? " is" : "s are"} attached to this message. They are the visual specification of what to build.`,
      "Match silhouette, proportions, construction, materials, and colour from the images. The text request wins for scale in metres and anything to omit.",
      "Do not invent a different design. If the image and the text disagree about appearance, the image wins unless the text explicitly overrides that part.",
      `Attached files: ${names.join(", ")}`,
    );
  }

  // the brief is what the request implies rather than what it says, so it is advice, the request above
  // still decides what gets built and wins any disagreement between the two
  if (String(brief ?? "").trim().length > 0)
  {
    lines.push(
      "",
      focused_asset
        ? "Design brief expanded from that request. Use it to clarify proportions, construction, parts and materials. It cannot cap parts, materials or triangles. Where it conflicts with the request or the attached images, ignore it."
        : "Design brief expanded from that request. Treat it as the default specification for anything the request left unsaid, and build to this level of detail. Where the brief and the request disagree, the request wins. Where the brief is wrong about this subject, correct it rather than following it.",
      String(brief).trim(),
    );
  }

  // the library answer goes last, after the request and the brief, because it is the part most likely
  // to be skipped and the part that decides whether this ends up boxes or a furnished room
  const reuse_lines = reuse_prompt_lines(reuse_plan);
  if (reuse_lines.length > 0)
  {
    lines.push("", ...reuse_lines);
  }

  // a revision goes after even that, it is the instruction the rest of this prompt most needs overriding by,
  // because everything above is written for building something that does not exist yet
  if (revision)
  {
    lines.push("", ...asset_revision_prompt_lines(revision));
  }

  return lines.join("\n");
}
