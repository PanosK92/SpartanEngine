/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { edit_tool, read_only, register_tool } from "../core/registry.mjs";

register_tool(
  "spline_query",
  [
    "Read everything needed for spline math in one call: arc length in meters, closed loop flag, world space control points, and every spline_follower entity driving along it with speed, follow mode, progress and travel_time_seconds (length / speed).",
    "Omit id to auto-pick the spline that has followers. By default every camera in the world is projected onto the spline; pass closest_to as a comma separated list of entity ids or names to project specific entities instead.",
    "Each closest entry has arc_distance from the start and pass_time_seconds (arc_distance / follower speed), which are the exact sequencer camera cut moments, no sampling needed on your side.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    closest_to: z.string().optional(),
  },
  "spline_query",
  { annotations: read_only },
);

register_tool(
  "spline_distribute",
  [
    "Spread entities evenly along a spline by arc length in one call, no math needed on your side.",
    "Omit id to auto-pick the first spline entity. Omit entities to distribute every camera child of the spline entity; or pass entities as a comma separated list of ids or names.",
    "Entities keep their order along the road and their lateral offset and framing relative to it, so cameras stay aimed sensibly. Returns each entity with its new arc_distance and position.",
    "To move entities off the road use edge_offset: signed meters beyond the road edge (positive = right of travel, negative = left), tracking the road width at each point, so edge_offset 2 always clears the asphalt even when the width varies.",
    "Optional lateral_offset is signed meters from the road centerline instead (ignores road width); optional height places entities that many meters above the road surface.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    entities: z.string().optional(),
    edge_offset: z.number().optional(),
    lateral_offset: z.number().optional(),
    height: z.number().optional(),
  },
  "spline_distribute",
  { annotations: edit_tool },
);

register_tool(
  "world_landmarks",
  [
    "Scan the world for city-scale landmarks in one call: root entities plus any entity tagged landmark.",
    "Returns id, name, position, child_count, optional subtree bounding_box, and filters out ground/camera/sun noise.",
    "Use this before city development prompts such as connecting gas_station, dockyard, and airway with roads.",
  ].join(" "),
  {
    limit: z.number().int().min(1).max(1000).optional(),
    include_tagged: z.boolean().optional(),
  },
  "world_landmarks",
  { annotations: read_only },
);

register_tool(
  "spline_create_road",
  [
    "Create a driveable spline road in one call from world-space control points.",
    "points is a flat xyz list with at least two points, e.g. x0,y0,z0,x1,y1,z1. Defaults: profile road, conform_to_terrain true, mesh_enabled true.",
    "The road does not copy the terrain slope, it is regraded so no stretch exceeds max_grade_degrees (default 15), ramping up before hills and cutting through crests by up to max_cut.",
    "Carve the terrain to support the finished deck with cut and fill slopes. Moving or deleting the road restores the ground automatically.",
    "Prefer this over hand-building spline_point_* children. Returns entity receipt, point_count, and length.",
  ].join(" "),
  {
    points: z.string().describe("flat comma separated world xyz list, at least two points"),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    sidewalk_enabled: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    mesh_enabled: z.boolean().optional(),
    grade_limit_enabled: z.boolean().optional().describe("default true, regrade the road to a drivable slope"),
    max_grade_degrees: z.number().optional().describe("steepest allowed longitudinal slope, default 8"),
    max_cut: z.number().optional().describe("meters the road may sink into a hill before it ramps instead, default 20"),
    grade_smoothing: z.number().optional().describe("0 to 1, how much of the smoothed profile to take, default 0.9"),
    smoothing_length: z.number().optional().describe("meters of arc the elevation is averaged over, raise to iron out rolling terrain, default 160"),
    embankment_enabled: z.boolean().optional().describe("default true, sloped banks fill the gap under a raised deck"),
    embankment_slope_degrees: z.number().optional().describe("fill slope angle, default 50"),
    embankment_max_height: z.number().optional().describe("above this the deck reads as a viaduct, default 8"),
    carve_terrain: z.boolean().optional().describe("grade the ground to meet the road. Defaults to true for terrain-following roads and false for fixed heights. Leave off for bridges."),
    carve_bed_drop: z.number().optional().describe("how far the graded bed sits below the road surface, default 0.15"),
    carve_fill_slope_degrees: z.number().optional().describe("embankment face angle, default 33"),
    carve_cut_slope_degrees: z.number().optional().describe("cut face angle, default 45"),
    carve_max_shoulder: z.number().optional().describe("how far cut and fill faces may reach from the road, default 60"),
  },
  "spline_create_road",
  { annotations: edit_tool },
);

register_tool(
  "spline_set_control_points",
  [
    "Replace or append world-space control points on an existing spline, then regenerate the road mesh when mesh_enabled.",
    "points is a flat xyz list. append false replaces all spline_point_* children; append true adds more points.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]),
    points: z.string().describe("flat comma separated world xyz list"),
    append: z.boolean().optional(),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    mesh_enabled: z.boolean().optional(),
  },
  "spline_set_control_points",
  { annotations: edit_tool },
);

register_tool(
  "spline_reroute",
  [
    "Reroute an existing spline road around buildings, districts, and other roads without deleting its lights/cameras/props.",
    "Captures child lateral offsets, skirts obstacles with clearance, regenerates the mesh, then redistributes cameras/lights/road props along the new path.",
    "Also reclaims stranded road_light_* / road_prop_* furniture left behind by earlier edits and reparents it under the road.",
    "Pass id or name (defaults to spline_road). Optional from/to landmark names snap ends to district edges. Optional via adds midpoints.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]).optional(),
    name: z.string().optional().describe("spline entity name, e.g. spline_road"),
    from: z.string().optional().describe("start landmark name or id"),
    to: z.string().optional().describe("end landmark name or id"),
    via: z.string().optional().describe("optional flat xyz midpoints"),
    clearance: z.number().optional().describe("meters of padding around obstacles, default 14"),
    keep_children: z.boolean().optional().describe("default true, redistribute lights/cameras/props"),
  },
  "spline_reroute",
  { annotations: edit_tool },
);

register_tool(
  "spline_connect",
  [
    "Connect ordered landmarks with one spline road. landmarks is a comma separated list of entity names or ids, at least two.",
    "Approaches district edges instead of centers, so roads do not drive through runways, yards, or building footprints.",
    "Skirts large root AABBs by default (avoid_obstacles true, clearance 12, standoff clearance+4). Optional via adds explicit midpoints for arterial routing.",
    "For a network, prefer one arterial with spur branches and junctions, not a complete triangle between every landmark.",
  ].join(" "),
  {
    landmarks: z.string().describe("comma separated entity names or ids, at least two"),
    name: z.string().optional(),
    parent_id: z.string().optional(),
    via: z.string().optional().describe("optional flat xyz midpoints for planned arterial routing"),
    avoid_obstacles: z.boolean().optional().describe("default true, detour around large root entity bounds including destinations"),
    clearance: z.number().optional().describe("meters of padding around obstacles, default 12"),
    standoff: z.number().optional().describe("meters outside landmark bounds for approach points, default clearance+4"),
    road_width: z.number().optional(),
    curve_alpha: z.number().optional().describe("catmull-rom knot spacing, 0 uniform, 0.5 centripetal (default, no bulges between uneven points), 1 chordal"),
    profile: z.enum(["road", "wall", "tube", "fence", "channel"]).optional(),
    conform_to_terrain: z.boolean().optional(),
    closed_loop: z.boolean().optional(),
    sidewalk_enabled: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    mesh_enabled: z.boolean().optional(),
    grade_limit_enabled: z.boolean().optional().describe("default true, regrade the road to a drivable slope"),
    max_grade_degrees: z.number().optional().describe("steepest allowed longitudinal slope, default 8"),
    max_cut: z.number().optional().describe("meters the road may sink into a hill before it ramps instead, default 20"),
    grade_smoothing: z.number().optional().describe("0 to 1, how much of the smoothed profile to take, default 0.9"),
    smoothing_length: z.number().optional().describe("meters of arc the elevation is averaged over, raise to iron out rolling terrain, default 160"),
    embankment_enabled: z.boolean().optional().describe("default true, sloped banks fill the gap under a raised deck"),
    embankment_slope_degrees: z.number().optional().describe("fill slope angle, default 50"),
    embankment_max_height: z.number().optional().describe("above this the deck reads as a viaduct, default 8"),
    carve_terrain: z.boolean().optional().describe("grade the ground to meet the road. Defaults to true for terrain-following roads and false for fixed heights. Leave off for bridges."),
    carve_bed_drop: z.number().optional().describe("how far the graded bed sits below the road surface, default 0.15"),
    carve_fill_slope_degrees: z.number().optional().describe("embankment face angle, default 33"),
    carve_cut_slope_degrees: z.number().optional().describe("cut face angle, default 45"),
    carve_max_shoulder: z.number().optional().describe("how far cut and fill faces may reach from the road, default 60"),
  },
  "spline_connect",
  { annotations: edit_tool },
);

register_tool(
  "spline_junction",
  [
    "Snap two or more existing spline roads so their nearest endpoints share one junction point and regenerate meshes.",
    "roads is a comma separated list of road entity names or ids. Optional point is an explicit world xyz junction; otherwise the nearest endpoints are averaged.",
    "Use after spline_connect legs so a network meets cleanly at shared intersections.",
  ].join(" "),
  {
    roads: z.string().describe("comma separated spline road names or ids, at least two"),
    point: z.string().optional().describe("optional single world xyz junction point"),
  },
  "spline_junction",
  { annotations: edit_tool },
);

register_tool(
  "spline_decorate",
  [
    "Turn a bare spline road into a readable street: optional sidewalks, street-light poles with calibrated point lights, and roadside barrier props.",
    "Pass the road id. Defaults: sidewalks on, lights on, props on, spacing 28m, replace previous road_light_* / road_prop_* decoration.",
    "Call this after spline_connect / spline_junction. For richer custom decoration, still use entity_create_primitive_batch under a roadside parent.",
  ].join(" "),
  {
    id: z.union([z.string(), z.number().int()]),
    spacing: z.number().optional().describe("meters between light poles, default 28"),
    lights: z.boolean().optional(),
    props: z.boolean().optional(),
    sidewalks: z.boolean().optional(),
    sidewalk_width: z.number().optional(),
    road_width: z.number().optional(),
    replace: z.boolean().optional(),
  },
  "spline_decorate",
  { annotations: edit_tool },
);

register_tool(
  "street_fit",
  [
    "Seat buildings against the finished sidewalk they face: turns each one parallel to the street, slides its front to the sidewalk edge, sets its ground floor to sidewalk height, and paves what is left between the two (steps and walls included).",
    "The editor does this by itself when a building is placed or moved, when a road changes and when a world loads (cvar world.street_snap, tag street_free exempts a building). action audit only measures, apply moves them in edit mode, changes writes what the automatic snap moved since the world loaded to output and saves the plants that went along. A building faces the street along its local -z. tags is a comma separated list of entity tags, every building when omitted.",
    "center and radius limit the area. output writes one csv row per building under cache/mcp/. Fitted buildings are tagged street_lot, their paving is generated and follows them.",
  ].join(" "),
  {
    action: z.enum(["audit", "apply", "changes"]).optional(),
    tags: z.string().optional().describe("comma separated building tags"),
    center: z.string().optional().describe("world xyz, whole world when omitted"),
    radius: z.number().positive().optional().describe("metres around center, default 200"),
    output: z.string().optional().describe("csv path inside cache/mcp/"),
  },
  "street_fit",
  { annotations: edit_tool },
);
register_tool(
  "district_blockout",
  [
    "Block out one city district in a single call: root landmark parent, greybox massing, and calibrated lights.",
    "Presets: market, downtown (skyscrapers), park, industrial, residential, parking, plaza, gas_station.",
    "position is world xyz. footprint is width,depth meters. density is low, medium, or high. replace clears an existing same-named parent.",
    "Prefer this over hand-placing dozens of cubes. Use city_blockout to lay out many districts at once.",
  ].join(" "),
  {
    preset: z.enum(["market", "downtown", "skyscrapers", "park", "industrial", "residential", "parking", "plaza", "gas_station"]),
    name: z.string().optional(),
    position: z.string().optional().describe("world xyz, e.g. 10,0,-40"),
    footprint: z.string().optional().describe("width,depth meters"),
    rotation_y: z.number().optional(),
    seed: z.number().int().optional(),
    lights: z.boolean().optional(),
    density: z.enum(["low", "medium", "high"]).optional(),
    replace: z.boolean().optional(),
  },
  "district_blockout",
  { annotations: edit_tool },
);

register_tool(
  "city_blockout",
  [
    "Lay out a multi-district city skeleton as landmark roots ready for a later road pass.",
    "Default mix: downtown, market, park, industrial, residential, parking around center with corridor gaps and avoid_existing landmarks.",
    "districts is an optional comma list of presets or preset:name pairs, e.g. market:market_east,downtown:towers.",
    "Returns district receipts plus road_hints approach points. connect_roads defaults false; set true only if you also want spur roads now.",
  ].join(" "),
  {
    center: z.string().optional().describe("world xyz city center"),
    extent: z.number().optional().describe("half-size of city footprint in meters, default 220"),
    seed: z.number().int().optional(),
    districts: z.string().optional().describe("comma presets or preset:name pairs"),
    names: z.string().optional().describe("optional override names matching districts order"),
    footprints: z.string().optional().describe("flat width,depth pairs"),
    positions: z.string().optional().describe("flat world xyz list, one per district"),
    avoid_existing: z.boolean().optional().describe("default true, do not stamp on existing landmark AABBs"),
    corridor: z.number().optional().describe("meters of gap between districts for future roads, default 28"),
    lights: z.boolean().optional(),
    density: z.enum(["low", "medium", "high"]).optional(),
    replace: z.boolean().optional(),
    connect_roads: z.boolean().optional().describe("default false, roads are a second pass"),
  },
  "city_blockout",
  { annotations: edit_tool },
);
