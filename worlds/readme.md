# Worlds and their resources

Start the editor from the Spartan folder. Choose an example in the launcher or pass
`--world worlds/empty_example.world`. A game uses the same layout.

| Path from the project root | Purpose |
| --- | --- |
| worlds/game.world | Primary game scene. Its assets live in scripts/, meshes/, materials/, textures/ and other folders beside the executable. |
| worlds/&lt;name&gt;.world | An additional scene or example. The filename selects resources/&lt;name&gt;/ for its private assets. |
| scripts/, audio/, models/, surfaces/ | Shared scripts, sounds, models and surface libraries. Keep each car preset beside its model and prefab in models/cars/&lt;car&gt;/. |
| previews/, timelines/ | Scene previews, sequence XML files and recorded takes. |
| cache/generated/&lt;name&gt;/ | Disposable bakes. Authored terrain sculpt data belongs in the scene's terrain/ folder. |

Use lowercase snake_case and forward slashes in saved paths. A script in
`resources/roads_example/scripts/roads_example.lua` can load a file under `surfaces/`
directly. An external editor uses the project's content and its own data/ folder.
The engine repository tracks the world XML files. The example archive supplies their assets.

## Packaging the example library

1. Close the editor. Check that each example has a matching resources/ folder and that all files are public.
2. From the repository root, run `powershell.exe -NoProfile -File tools\package_project.ps1`.
   This creates a fresh `project.7z`, tests it and prints its SHA-256. It includes only audio/,
   models/, previews/, resources/, scripts/, surfaces/ and timelines/.
3. Set the layout 2 digest in [the manifest](../data/project_package.xml). Test an offline
   install with the archive beside the executable in a checkout containing worlds/.
4. Back up the previous archive before uploading the replacement. Download the public
   file anonymously and verify its SHA-256. Publish the matching URL, digest and worlds
   together. Reusing a link means clients pinned to an older digest need an update.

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
| `blue_hour_example.world` | A house alone by the sea at an endless blue hour, with cloth curtains in the breeze, stepping stones to a door in the water and drifting lanterns |
| `terrain_example.world` | A sculpted island with six hands-on workshop boards, an editable dirt trail and brush-stamped rock |
| `weather_example.world` | A coastal observatory with a harbour light, a wind-driven anemometer and four weather presets |
| `ocean_example.world` | Pure open ocean with FFT waves, live marine life (whales, sharks, fish, jellyfish), underwater sun caustics, buoyancy cargo drops, swimming, and a drivable buoyant motorboat with live wakes. F boards/exits the boat (W/S/A/D/Shift, V camera), 1–4 switch sea states, C cycles clarity, M cycles marine life, G drops cargo, R resets |
| `audio_example.world` | A listening courtyard with a stereo panning fountain, a flyby pitch meter and matching bell strikes outdoors and in Resonance Hall |
| `particles_example.world` | Walk-through particle studies with a layered hearth, sparks, steam, snow and a spillway. Keys 1–9 toggle individual effects, 0 restores them all, and Space fires the burst chamber |
| `roads_example.world` | A small town on spline roads with lane markings, a junction, crossings, scripted traffic and a `SplineFollower` bus, with signs that explain how to build roads |
| `cinematic_example.world` | Meridian Flight, a five-shot sequence with a glider chase, a hilltop armillary and timed title and fade tracks |
| `ui_example.world` | A training court with a vitals display, recovery and damage pads, live scores and a keyboard menu |

Each one is covered in more depth in the docs: [scripting](../docs/scripting.md#world-companion-scripts), [systems](../docs/systems.md), [terrain](../docs/terrain.md), [roads](../docs/roads.md), [physics and vehicles](../docs/physics_and_vehicles.md#example-world) and [networking](../source/network/readme.md).

## Authoring

- The engine loads the script named after the world from its scripts/ folder.
  Keep related modules beside it and put scene-specific asset generators under sources/.
- MCP uses cache/mcp/ for scratch assets. Saving a world promotes the resources it uses.
  The MCP tool world_resource_directory_get reports the active resource directory.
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

A companion script can use [WorldMap](../docs/scripting.md#world-maps-and-road-races) to draw terrain, roads and routes. The world attribute `map_title` supplies an optional display name. The script chooses when to display a map, how to orient it and which entities to label.

## Vehicle prefabs

Example cars keep the preset, model and prefab together under
`models/cars/<car>/`. The prefab defines body fit, paint, lights,
exhaust and tire effects. An instance can override camera and display options
and add components such as the playground's `car_reset`.
See [Defining a car](../docs/physics_and_vehicles.md#defining-a-car).
