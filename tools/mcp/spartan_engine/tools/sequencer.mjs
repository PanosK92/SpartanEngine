/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

import { z } from "zod";
import { edit_tool, read_only, register_tool } from "../core/registry.mjs";
import { vector3 } from "./shapes.mjs";

// sequencer time arguments: seconds, or beat:N / bar:N (1 based, from the bpm grid) / marker:NAME, each with an optional +/-seconds
const sequencer_time = z.union([z.number().min(0), z.string().min(1)]);

register_tool("sequencer_get", "Read the sequencer state: duration, loop, playback time, preview flag, the sorted camera shots (with rig and move fields when animated), the spline_events track, the drive_events track (each with its speed keys and a live autopilot readout: staged, active, distance, speed_kmh, target_kmh, lateral_error, throttle, brake, steering), the current world time_scale, the cinematic block (curves per channel, titles, markers, music, bpm grid, fade colour) and the render status (active, frames_written, frames_total, directory, last_error, files, times).", {}, "sequencer_get", {
  annotations: read_only,
});

register_tool(
  "sequencer_set",
  "Set sequencer duration in seconds, loop flag, playhead time, widget visibility, or preview. preview true keeps the shot under the playhead driving the render camera while paused, so camera shots can be framed with sequencer_set time + screenshot_take. file opens another sequence first (a name like plan or plan.xml from timelines/, or a path), the same as picking it in the toolbar list or dropping it on the sequencer; the reply lists file and every sequence in the project. A world load returns to the world's own timelines/<world>.xml. Only the arguments you pass change.",
  {
    file: z.string().optional(),
    duration: z.number().min(1).max(3600).optional(),
    loop: z.boolean().optional(),
    time: sequencer_time.optional(),
    visible: z.boolean().optional(),
    preview: z.boolean().optional(),
  },
  "sequencer_set",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_drive",
  "Manually record an occupied car and nearby actors during play. Stop keeps the take in memory. Review pauses the live world. Use sequencer_playback to scrub or play, trim to set source offset and speed, or live to return. Save and load local drives by name.",
  {
    action: z.enum(["status", "record", "stop", "review", "trim", "live", "save", "load"]),
    name: z.string().regex(/^[A-Za-z0-9_-]{1,64}$/).optional(),
    offset: z.number().nonnegative().optional(),
    rate: z.number().min(0.05).max(4).optional(),
  },
  "sequencer_drive",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_race",
  "Arm before a four-car road race. arm_ai drives the occupied player car at green. replay freezes live physics and binds the take to the same car model on a live grid. Use sequencer_playback or sequencer_render with no drive events. live exits review or cancels recording. cars lists current camera target IDs, player first.",
  {
    action: z.enum(["status", "arm_ai", "arm", "replay", "trim", "live", "save", "load"]),
    name: z.string().regex(/^[A-Za-z0-9_-]{1,64}$/).optional().describe("local take name for save or load"),
    offset: z.number().nonnegative().optional().describe("source seconds at timeline zero for replay or trim"),
    rate: z.number().min(0.05).max(4).optional().describe("source seconds per timeline second"),
  },
  "sequencer_race",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_playback",
  "Control sequencer playback. While playing, the event under the playhead drives the render camera. Play stages every drive event car at its start pose once the play boot is done, entering (and unpausing) play mode itself when the sequence has drive events; stop rewinds, hands the cars back and leaves play mode again if play entered it.",
  {
    action: z.enum(["play", "pause", "stop"]),
    time: sequencer_time.optional().describe("play or pause: move the playhead here first. Camera events follow it; drive event cars are simulated, so they still start from their staged pose"),
  },
  "sequencer_playback",
  { annotations: edit_tool },
);

const sequencer_shot_schema = {
  camera: z.union([z.string(), z.number().int()]).optional().describe("camera entity id or name, omit for animated shots to use the shared sequencer_camera (created on demand, copies the live camera's lens and exposure)"),
  target: z.union([z.string(), z.number().int()]).optional().describe("entity to look at; with a target the look points are offsets in the target's local space. 'none' clears"),
  rig: z.boolean().optional().describe("animated shot, turned on automatically by any motion argument"),
  space: z.enum(["world", "anchor", "heading"]).optional().describe("world: fixed world positions. anchor: rigidly mounted on the anchor, rolls and pitches with it (bumper, wheel, hood cams). heading: follows the anchor's position and yaw but stays level (camera car, tracking and orbit shots)"),
  anchor: z.union([z.string(), z.number().int()]).optional().describe("entity the shot space follows, a car prefab resolves to its physics root and its space starts on the ground under the car, so y is height above the road (~0.55 frames the middle of a sports car). In anchor space +z is forward, +x right, +y up"),
  position_start: vector3.optional().describe("camera position at the shot start, in the shot space"),
  position_end: vector3.optional().describe("camera position at the shot end, in the shot space"),
  position: vector3.optional().describe("sets start and end together, a locked-off camera"),
  look_start: vector3.optional().describe("point looked at at the shot start, in the shot space (or offset from target)"),
  look_end: vector3.optional(),
  look: vector3.optional().describe("sets look start and end together"),
  fov: z.number().min(1).max(150).optional().describe("horizontal fov degrees for the whole shot, ~20 telephoto, ~40 normal, ~75 wide"),
  fov_start: z.number().min(0).max(150).optional(),
  fov_end: z.number().min(0).max(150).optional().describe("animate to this fov, a zoom"),
  aperture: z.number().min(0).max(32).optional().describe("f-stop, low values (1.4-2.8) give shallow depth of field with auto focus on the screen centre"),
  portrait_light: z.number().min(0).max(100000).optional().describe("portrait key light in lux at the face, with a cooler rim. Zero uses only scene lighting"),
  exposure_bias: z.number().min(-10).max(10).optional().describe("shot compensation in stops relative to the camera's automatic exposure"),
  roll: z.number().min(-45).max(45).optional().describe("dutch angle degrees"),
  shake: z.number().min(0).max(3).optional().describe("handheld sway 0-1, anchor space also adds engine vibration"),
  lag: z.number().min(0).max(2).optional().describe("heading space only, seconds the camera heading trails the car so it swings out into corners"),
  ease: z.enum(["linear", "in_out", "in", "out"]).optional().describe("motion curve from start to end over the shot, default in_out"),
  move: z.enum(["rig", "orbit", "dolly_zoom", "path", "portrait"]).optional().describe([
    "portrait: position and look offsets from the animated player's eyes, +Z in front of the face. Defaults to a 1 m distance and 26 degree horizontal FOV. Focus follows the eyes when depth of field is enabled.",
    "camera move. rig: position/look start to end. orbit: circles the target (or look point) from orbit_angle_start to orbit_angle_end degrees at orbit_radius/orbit_height, pair with a sequencer_time span at 0 for a frozen-time Matrix shot.",
    "dolly_zoom: moves position_start to position_end while the fov compensates so the subject keeps its size (vertigo). path: flies along a spline (path) from path_start to path_end (0-1), offset by position_start/end in the path frame, looking at target or ahead",
  ].join(" ")),
  orbit_radius: z.number().min(0.1).max(500).optional(),
  orbit_height: z.number().min(-100).max(500).optional().describe("meters above the orbit centre"),
  orbit_angle_start: z.number().min(-3600).max(3600).optional().describe("degrees around the centre measured from the target's (or anchor's) forward: 0 faces its nose, 90 its side, 180 its tail"),
  orbit_angle_end: z.number().min(-3600).max(3600).optional(),
  orbit_rise: z.number().min(-100).max(100).optional().describe("meters the camera climbs over the shot"),
  path: z.union([z.string(), z.number().int()]).optional().describe("spline entity for move path, setting it implies move path"),
  path_start: z.number().min(0).max(1).optional(),
  path_end: z.number().min(0).max(1).optional(),
  blend_in: z.number().min(0).max(10).optional().describe("seconds the shot blends in from the previous shot's pose instead of cutting, ~0.3 whip pan, 1-2 smooth transition"),
};

register_tool(
  "sequencer_event_add",
  [
    "Add a camera shot at a time in seconds; it stays live until the next shot.",
    "A plain cut takes camera (+ optional target lock). An animated shot moves the camera from position_start to position_end and look_start to look_end over its duration in a chosen space",
    "(world, anchor rigidly mounted on a car, heading = level camera car following a car), with fov zoom, aperture, roll, handheld shake and ease.",
    "Camera poses are applied after physics and before rendering, so car mounted shots never lag. Consecutive shots cut hard: temporal history is reset.",
  ].join(" "),
  {
    time: sequencer_time,
    ...sequencer_shot_schema,
  },
  "sequencer_event_add",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_event_update",
  "Change any field of an existing shot by index (time, camera, target, or any rig field). Pass target 'none' to clear the lock, rig false to turn animation off. Events are re-sorted by time, so re-read indices from the returned state.",
  {
    index: z.number().int().min(0),
    time: sequencer_time.optional(),
    ...sequencer_shot_schema,
  },
  "sequencer_event_update",
  { annotations: edit_tool },
);

const sequencer_drive_schema = {
  car: z.union([z.string(), z.number().int()]).optional().describe("any entity of a drivable car, defaults to the first drivable car"),
  spline: z.union([z.string(), z.number().int()]).optional().describe("road spline entity id or name the car follows"),
  start_distance: z.number().min(0).optional().describe("meters along the (possibly reversed) spline where the car is staged at rest"),
  lane_offset: z.number().optional().describe("meters right of the spline centerline"),
  max_lateral_g: z.number().min(0.1).max(2).optional().describe("corner speed limit, the autopilot brakes ahead of corners to respect it, ~0.7 wet, ~1.0 dry"),
  reverse: z.boolean().optional().describe("drive from the spline end toward its start"),
  speed_keys: z.array(z.number()).optional().describe("flat pairs of absolute timeline seconds and target km/h, e.g. [2,0,6,160,9,70]; linear between keys, held past the ends"),
  rev_keys: z.array(z.number()).optional().describe("flat pairs of absolute timeline seconds and throttle 0-1, e.g. [7,0,7.4,1,8,0.2]; between the first and last key, wherever the speed keys hold the car at 0 and it has stopped, it sits in neutral on the handbrake and revs on the spot, so one event can rev, drive, park and rev again"),
  burnouts: z.array(z.number()).optional().describe("flat triples of start seconds, end seconds and throttle 0.82-1, e.g. [4,7,1]; while the speed keys hold the car at 0 it does a line lock burnout in first gear (fronts braked, rears spinning, tire smoke) and launches when the span ends and the speed keys rise; wins over rev_keys, [] clears"),
};

register_tool(
  "sequencer_drive_add",
  [
    "Add a drive event on the third track: during [start, end] a drivable car is driven along a road spline by an autopilot through the real vehicle simulation",
    "(pure pursuit steering, speed keys, corner speed limiting), so the body pitches, rolls and the rain on it reacts to real accelerations.",
    "Only works in play mode: sequencer_playback play (or sequencer_render start) stages the car at rest at start_distance, holds it on the handbrake until start, and after end brakes it to a stop.",
    "Several drive events on the same car are takes: the earliest stages at play start, each later one teleports the car to its own spline when its start comes, rolling at its first keyed speed (a hard cut to another location, cut the camera at the same time).",
  ].join(" "),
  {
    start: sequencer_time,
    end: sequencer_time,
    ...sequencer_drive_schema,
  },
  "sequencer_drive_add",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_drive_update",
  "Change any field of an existing drive event by index. speed_keys and rev_keys replace the whole profile.",
  {
    index: z.number().int().min(0),
    start: sequencer_time.optional(),
    end: sequencer_time.optional(),
    ...sequencer_drive_schema,
  },
  "sequencer_drive_update",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_drive_remove",
  "Remove one drive event by index, or pass all=true to clear every drive event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_drive_remove",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_render",
  [
    "Render the sequence to a png frame sequence (frame_00000.png ...) at a fixed timestep: every frame advances simulation, physics and rain by exactly 1/fps however long it takes to draw,",
    "text and editor overlays are left out, and the playback restarts from a preroll before time 0 so staged cars settle. Drive events need play mode (unpaused).",
    "action start returns immediately, poll with action status or sequencer_get until render.active is false. directory is relative to the project root. stride keeps every nth frame for quick previews; start/end capture a sub range but always simulate from 0.",
  ].join(" "),
  {
    action: z.enum(["start", "stop", "status"]),
    fps: z.number().min(1).max(120).optional(),
    start: sequencer_time.optional(),
    end: sequencer_time.optional(),
    preroll: z.number().min(0).max(30).optional(),
    stride: z.number().int().min(1).optional(),
    directory: z.string().optional(),
  },
  "sequencer_render",
  { annotations: edit_tool },
);

const sequencer_ease = z.enum(["linear", "in_out", "in", "out", "hold"]);
const sequencer_curve_schema = {
  time: sequencer_time.optional().describe("set: key time. remove: removes the key within 0.05 s"),
  value: z.number().optional(),
  ease: sequencer_ease.optional().describe("shape of the segment arriving at the key, hold steps (a cut), default in_out"),
  keys: z.array(z.union([
    z.object({ time: sequencer_time, value: z.number(), ease: sequencer_ease.optional() }),
    z.array(z.union([z.number(), z.string()])).min(2).max(3),
  ])).optional().describe("several keys at once, [{time, value, ease}] or [[time, value, ease?]]"),
  replace: z.boolean().optional().describe("with keys, clear the channel first"),
  start: sequencer_time.optional().describe("span start"),
  end: sequencer_time.optional().describe("span end"),
  ramp: z.number().min(0).max(10).optional().describe("span: seconds to ramp in and out, 0 cuts, default 0.25"),
  base: z.number().optional().describe("span: value outside the span, defaults to the current curve value"),
  index: z.number().int().min(0).optional().describe("remove: key index"),
  all: z.boolean().optional().describe("clear: every channel of the group"),
};
const sequencer_curve_text = [
  "Curves are eased keys on the sequencer timeline, held flat before the first and after the last key; channels without keys leave the engine alone and everything is restored when playback stops.",
  "action set (time + value, or keys), span (value between start and end with ramps, replacing keys inside: the fastest way to make a moment), remove (index or time), clear (channel, or all), list.",
  "Omitting action means set when value or keys are given, else list. Times accept seconds, beat:N, bar:N or marker:NAME with an optional +/-seconds.",
].join(" ");

register_tool(
  "sequencer_time",
  [
    "Slow motion and frozen time on the sequencer timeline: the time_scale channel scales the world clock (physics, cars, particles, rain, ocean, animation) while the timeline and the camera keep running in real time.",
    "0 freezes the world, so a span at 0 under an orbit shot is a Matrix style bullet time sweep; 0.25 is classic slow motion; >1 speeds up.",
    "World audio is pitched down and muffled with the slow down unless sequencer_audio slowmo_audio is off, music stays clean. Drive speed keys are timeline seconds, so a car covers less road during slow motion.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list"]).optional(),
    channel: z.enum(["time_scale"]).optional(),
    ...sequencer_curve_schema,
  },
  "sequencer_time",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_world",
  [
    "Animate the environment over the sequence: time_of_day (local solar hours, values past 24 run into the next day, so 17.5 to 20.5 is a sunset), rain, clouds and puddles (0-1) and wind (m/s).",
    "While time_of_day is keyed the environment clock is pinned so only the keys move the sun. World channels have no neutral value: a span needs base when the channel has no keys yet.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list"]).optional(),
    channel: z.enum(["time_of_day", "rain", "clouds", "wind", "puddles"]).optional(),
    ...sequencer_curve_schema,
  },
  "sequencer_world",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_audio",
  [
    "Mix the showcase audio over time. Curves: gain_vehicle (engine, tyres, wind on the car), gain_ambience (rain, wind, ocean), gain_sfx (everything else), gain_music, each 0-4 with 1 neutral, and muffle 0-1 (a low pass on the world groups, the underwater or dream feel).",
    "group can stand in for channel (vehicle, ambience, sfx, music). Typical cut: span gain_vehicle down and gain_music up under a montage, then swap back for an engine moment.",
    "action music sets the music clip (path relative to the project root or absolute, start = timeline second the song starts, offset = seconds into the song, volume); it plays in sync with the playhead during live playback only, not in sequencer_render or capture stills.",
    "action slowmo_audio (enabled) toggles the pitch and muffle that follow time_scale. action meter returns each group's peak (and dB) since the previous meter call plus its gain, muffle and pitch, call it twice during playback to check the mix.",
    "action group (entity + group) assigns every audio source under an entity to a mixer group when auto detection got it wrong.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list", "music", "slowmo_audio", "meter", "group"]).optional(),
    channel: z.enum(["gain_vehicle", "gain_ambience", "gain_sfx", "gain_music", "muffle"]).optional(),
    group: z.string().optional().describe("curve actions: vehicle, ambience, sfx or music as a channel shortcut. action group: auto, vehicle, ambience, sfx or music"),
    entity: z.union([z.string(), z.number().int()]).optional().describe("action group: entity whose audio sources are reassigned"),
    path: z.string().optional().describe("action music: audio file, empty string removes the music"),
    offset: z.number().min(0).optional().describe("action music: seconds into the song at its start time"),
    volume: z.number().min(0).max(4).optional(),
    enabled: z.boolean().optional().describe("action slowmo_audio"),
    ...sequencer_curve_schema,
  },
  "sequencer_audio",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_overlay",
  [
    "Transitions and titles drawn over the final image, kept in clean captures and renders. Curves: fade (0 clear to 1 solid fade_color) and letterbox (target aspect such as 2.39 or 2.0, below 1 is off; animating from 0 slides the bars in from the screen aspect).",
    "action fade_in / fade_out (time, duration) writes the two fade keys for you, fade_color (color r,g,b 0-1) sets the fade colour (black by default, white for a flash).",
    "action title (text, start, end or duration, position center / lower_third / top or x,y as screen fractions, large, fade seconds, color, style plain / trailer / legend, kicker, accent) adds a title card. style trailer: centered tracked capitals that slowly track out, kicker above in the accent colour, a hairline rule and the text's later lines as a tagline below. style legend: a left aligned caption card at x,y (its top left), tracked kicker, the first text line as headline and later lines as body, sliding in from the left, title_update (index + fields), title_remove (index or all).",
    "Use \\n in text for a second line.",
    sequencer_curve_text,
  ].join(" "),
  {
    action: z.enum(["set", "span", "remove", "clear", "list", "fade_in", "fade_out", "fade_color", "title", "title_update", "title_remove"]).optional(),
    channel: z.enum(["fade", "letterbox"]).optional(),
    text: z.string().optional(),
    duration: z.number().min(0).max(600).optional().describe("title length, or fade_in/fade_out length (default 1)"),
    position: z.enum(["center", "lower_third", "top"]).optional(),
    x: z.number().min(0).max(1).optional(),
    y: z.number().min(0).max(1).optional(),
    large: z.boolean().optional().describe("title font size, default true"),
    fade: z.number().min(0).max(10).optional().describe("title fade in and out seconds, default 0.5"),
    color: vector3.optional().describe("title colour or fade_color, rgb 0-1"),
    style: z.enum(["plain", "trailer", "legend"]).optional().describe("title layout and animation, default plain"),
    kicker: z.string().optional().describe("small tracked line above the title in the accent colour, trailer and legend styles"),
    accent: vector3.optional().describe("trailer and legend accent colour (kicker, trailer rule), rgb 0-1"),
    ...sequencer_curve_schema,
  },
  "sequencer_overlay",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_markers",
  [
    "Beat sync and named moments. action grid sets bpm, beat_offset (seconds of the first downbeat), beats_per_bar and snap (panel dragging snaps to beats, hold Alt to disable).",
    "With a grid every time argument of the sequencer tools accepts beat:N and bar:N (1 based), e.g. cut on bar:5 and slow down from beat:17-0.1.",
    "action set (name, time) adds or moves a named marker, usable as marker:NAME; remove (index, name or all); resolve (times) turns references into seconds; list returns the state.",
    "action analyze listens to the music (path, or the clip set with sequencer_audio music): bpm, confidence, first_downbeat, bar_energy and sections (intro, build, drop, breakdown, outro) in song seconds plus timeline seconds.",
    "With apply (default true) it makes the file the music clip, fits the beat grid at the clip's start and offset and marks each section start on the timeline (marker:drop, marker:build_2...).",
    "To begin the music at a section, set the sequencer_audio music offset to that section's start and analyze again.",
  ].join(" "),
  {
    action: z.enum(["list", "set", "remove", "grid", "resolve", "analyze"]).optional(),
    path: z.string().optional().describe("analyze: mp3 or wav, absolute or relative to the project root, defaults to the music clip"),
    apply: z.boolean().optional().describe("analyze: set the grid and section markers, default true"),
    name: z.string().optional(),
    time: sequencer_time.optional(),
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
    bpm: z.number().min(0).max(400).optional().describe("0 turns the grid off"),
    beat_offset: z.number().optional(),
    beats_per_bar: z.number().int().min(1).max(16).optional(),
    snap: z.boolean().optional(),
    times: z.array(sequencer_time).optional(),
  },
  "sequencer_markers",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_sample",
  "Read what the sequence does at given times without moving the playhead: the active shot (index, move, target), beat and bar, time_scale plus every keyed track value, visible titles and a marker when one sits within 0.05 s. Cheap, use it to check a cut before capturing stills with sequencer_capture.",
  {
    times: z.array(sequencer_time).min(1).max(256),
  },
  "sequencer_sample",
  { annotations: read_only },
);

register_tool(
  "sequencer_event_remove",
  "Remove one camera cut event by index, or pass all=true to clear every event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_event_remove",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_spline_add",
  "Add a spline follower event on the second track. During the window from start to end (seconds) the follower entity is driven along its spline by the timeline, so it moves only while the playhead is inside the window and holds at the edges otherwise. follower accepts an entity id or an entity name that has a SplineFollower component.",
  {
    start: z.number().min(0),
    end: z.number().min(0),
    follower: z.union([z.string(), z.number().int()]),
  },
  "sequencer_spline_add",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_spline_update",
  "Change the start, end or follower of an existing spline event by index. Only the arguments you pass change.",
  {
    index: z.number().int().min(0),
    start: z.number().min(0).optional(),
    end: z.number().min(0).optional(),
    follower: z.union([z.string(), z.number().int()]).optional(),
  },
  "sequencer_spline_update",
  { annotations: edit_tool },
);

register_tool(
  "sequencer_spline_remove",
  "Remove one spline follower event by index, or pass all=true to clear every spline event.",
  {
    index: z.number().int().min(0).optional(),
    all: z.boolean().optional(),
  },
  "sequencer_spline_remove",
  { annotations: edit_tool },
);
