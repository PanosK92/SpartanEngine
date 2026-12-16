# Worlds and their resources

This directory holds one thing: the `<world>.world` XML files (and this README). It is
version controlled and flat; the Git ignore rules allow only `*.world` and `README.md`.

Everything else a world needs lives in `binaries/project/<world>_resources/`, the folder
named after the world file plus `_resources` (`physics_example.world` -> `physics_example_resources/`):
its Lua scripts in `scripts/`, engine baked `meshes/`, `materials/` and `textures/`,
audio, authored areas with their own pipelines, the offline generators under `sources/`
and the disposable `generated_cache/`. `binaries/` is excluded from Git and distributed
through the Dropbox `project.7z` download.

`binaries/project/README.md` is the layout contract: where every kind of file goes, how
cars are organised (`models/cars/<car>/` holds the car's preset, model and
prefab), which folders are shared, how to move or delete assets safely and how to
publish the package. Read it before touching assets.

## The worlds

| World | What it shows |
| ----- | ------------- |
| `empty_example.world` | The smallest complete world, a character camera, a sun and a floor; the template for new worlds |
| `sponza_example.world` | The Sponza atrium, a rendering reference |
| `lighting_example.world` | ReSTIR path-traced exhibits on penumbra, Cornell-box colour bleed and metal roughness. E switches the shadow source size |
| `pbr_materials_example.world` | Material models side by side; also the WebGPU test world |
| `human_example.world` | Studio portrait + playable courtyard character showcase: Christensen-Burley SSS, 4K micro-pore skin, Marschner strand hair, refractive eyes, XPBD cloth, 3rd/1st-Person/Free Cam locomotion (WASD/Shift/Space), stairs/ramp/paver Foot IK, and interactive hinged door & sittable benches/lounge chairs (F) |
| `ferrari_showroom_example.world` | A studio showroom with a car on a turntable and emissive light tubes |
| `car_playground_example.world` | A test pad for driving and tuning cars; loads in seconds |
| `physics_example.world` | One station per physics feature: bodies, joints, cloth, ragdolls, buttons that replay each experiment |
| `destruction_example.world` | Real-time 3D Voronoi destruction proving ground: radial spiderweb glass pavilion, anchored siege breach walls, progressive-collapse marble colonnade, wrecking-ball demolition yard, explosive barrel bunker and secondary-fracture obsidian monolith. LMB/G fires (1–4 switch weapons), T toggles slow-motion, R resets all |
| `navigation_example.world` | Navmesh, crowd agents, path queries and doors that trigger a rebuild |
| `multiplayer_example.world` | A UDP server and client in one script, run two instances |
| `visual_scripting_example.world` | The visual scripting tutorial, four stations with commented graphs |
| `liminal_space_example.world` | An infinite procedural floor of buildings streamed in chunks, with a stalker and a soundscape |
| `dreamcore_example.world` | A procedural walkable tile city over the ocean |
| `terrain_example.world` | A sculpted island with six hands-on workshop boards, an editable dirt trail and brush-stamped rock |
| `weather_example.world` | A coastal observatory with a harbour light, a wind-driven anemometer and four weather presets |
| `ocean_example.world` | Pure open ocean with FFT waves, live marine life (whales, sharks, fish, jellyfish), underwater sun caustics, buoyancy cargo drops, swimming, and a drivable buoyant motorboat with live wakes. F boards/exits the boat (W/S/A/D/Shift, V camera), 1–4 switch sea states, C cycles clarity, M cycles marine life, G drops cargo, R resets |
| `audio_example.world` | A listening courtyard with a stereo panning fountain, a flyby pitch meter and matching bell strikes outdoors and in Resonance Hall |
| `particles_example.world` | Walk-through particle studies with a layered hearth, sparks, steam, snow and a spillway. Keys 1–9 toggle individual effects, 0 restores them all, and Space fires the burst chamber |
| `roads_example.world` | Spline roads, a junction, layered asphalt and markings, scripted traffic and a `SplineFollower` bus |
| `cinematic_example.world` | Meridian Flight, a five-shot sequence with a glider chase, a hilltop armillary and timed title and fade tracks |
| `ui_example.world` | A training court with a vitals display, recovery and damage pads, live scores and a keyboard menu |

Each one is covered in more depth in the docs: [scripting](../docs/scripting.md#world-companion-scripts), [systems](../docs/systems.md), [terrain](../docs/terrain.md), [physics and vehicles](../docs/physics_and_vehicles.md#example-world) and [networking](../source/network/README.md).

The short version:

- World scripts are `project/<world>_resources/scripts/<world>.lua` (the companion script,
  run by the engine on every load) and `<world>_<part>.lua` for the rest, for example
  `liminal_space_example.lua`, `liminal_space_stalker.lua` and `liminal_space_soundscape.lua`.
  Do not put Lua in this directory.
- Do not put one world's content in shared folders, in another world's folder, in
  `project/mcp/` (which must not exist), in new top-level `project/` folders or in
  `tools/`. `tools/` is for engine and project tooling; generators of a single world's
  assets go in `<world>_resources/sources/`.
- MCP tools keep their scratch cache, screenshots (`thumbnails/`), catalogs and
  `viewpoints.json` in `binaries/cache/mcp/` (never under `binaries/project/`). When a
  world is saved, any referenced MCP cache mesh, material, texture or prefab is
  automatically promoted into that world's `<world>_resources/` folder. The folder a
  world uses is reported by `world_resource_directory_get`.
- The engine runs from `binaries/`, so references in worlds and scripts use paths such as
  `project/liminal_space_example_resources/audio/door_slam.wav` and
  `project/liminal_space_example_resources/scripts/liminal_space_example.lua`, in script components and in
  `dofile`. Tools run from the repository root use `binaries/project/...` for the same files.
- When adding or moving an asset, update its references and the tools that generate or load
  it, then load the world in the engine and check the log. A local change does not reach
  anyone else until the project package is published again.

Generated world caches use lossless LZ4 compression automatically. Existing raw
caches are accepted and converted on a successful read; incompressible payloads
stay raw inside the versioned format. Each file is size-bounded and checksummed,
and a missing or invalid cache is rebuilt from its inputs. No asset reimport or
world-file conversion is required.

After world preparation and successful saves, the engine trims each world's
`generated_cache/` directory to a 2 GiB budget, evicting the least recently used
entries first. This is a budget for disposable build data, not for the world or
its assets. Evicted entries are regenerated when needed; a working set larger
than the budget can therefore cost additional build time. Authored meshes,
textures, materials, world XML and terrain sculpt layers are outside this
cleanup. Cache files are replaced only after the new file is fully written.

The Ferrari showroom's warm, red and cyan tubes use separate emissive materials.
After downloading an older project package, run
`node tools/worlds/showroom_emitters.mjs` from the repository root to generate
them from the saved light colors and the existing `ceiling_light.xml` material.
Include the resulting `tube_*_emitter.xml` assets in the next project package.
The showcase explicitly sets bloom and mist density in its `ConsoleVariables`.

Atmospheric air is always present. All lights scatter through that air; nearby
light scattering retains a distance budget under each light's Performance settings.
The Atmosphere controls add mist to the baseline air: `r.atmosphere.mist_density`
is the amount, `mist_height` is its altitude scale, `ground_mist` sets its relative
concentration near terrain, and `mist_variation` controls its wind-driven breakup.
Zero mist density means clear air, with distant atmospheric haze still present.
The showroom sets mist density to one. Each world saves its own values.
Old `r.fog` settings load as mist density with their original values. The legacy
per-light Volumetric flag is ignored; shadows control occlusion, not scattering.


## World map

In a world with a map title, press **M** or **Start** to open the map. While
driving, the minimap rotates to keep the car pointing up. The **N** marker
tracks north along the edge. On foot and on the full map, north stays up and
the blue arrow shows your heading. One gold waypoint stays active across car
changes until you replace it, clear it or stop play.

| Action | Mouse and keyboard | Gamepad |
| --- | --- | --- |
| Set or replace a waypoint | Click a location name or a point on the map, or press Enter at the centre | A at the centre |
| Pan | Drag or use the arrow keys | Left stick |
| Zoom | Scroll at the pointer | LB / RB |
| Locate the player | Home | Y |
| Clear the waypoint | Right-click or Backspace | X |
| Close and resume | M or Esc | Start or B |

Solid gold follows the connected traffic lanes. Dots show the gap to a road
or a direct bearing when no route is available. The distance readout indicates
which mode is active.

The world's `map_title` attribute enables the HUD. The satellite view is
generated in memory from the terrain heightfield, sea level and vegetation
coverage. Roads come from the generated spline frames in world space. Add a
`map_label=NAME` tag to a landmark to show its name at its current position.
Zoom in to separate nearby names. No map export or floating text is required.

## Vehicle prefabs

Example cars keep the preset, model and prefab together under
`project/models/cars/<car>/`. The prefab defines body fit, paint, lights,
exhaust and tire effects. An instance can override camera and display options
and add components such as the playground's `car_reset`.
See [Defining a car](../docs/physics_and_vehicles.md#defining-a-car).
