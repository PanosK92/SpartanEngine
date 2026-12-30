# Physics and vehicles

## Physics

Spartan uses **PhysX** ([`source/physics/physics_world.cpp`](../source/physics/physics_world.cpp)) with the TGS solver and continuous collision detection.

### Fixed timestep

Spartan advances the PhysX scene at **1,000 Hz**, using a [fixed 1 ms step](../source/physics/physics_step.h). `PhysicsWorld::Tick` accumulates elapsed game time and carries fractional milliseconds into the next frame. At 60 FPS and normal speed, most frames schedule 16 or 17 steps. Slow motion reduces the number of steps per frame while keeping each step at 1 ms.

Real-time play caps catch-up at 40 ms per frame. Fixed-rate captures allow up to one second per frame. Loading and pausing clear the accumulator. By default, physics runs on a worker while the frame renders.

```
PhysicsWorld::Tick         decide step count
World::Tick                components read and write bodies
PhysicsWorld::Simulate     start the steps on a worker
Renderer::Tick             render in parallel
PhysicsWorld::WaitForSimulation
```

Vehicles and cloth register with `PhysicsWorld::RegisterStepCallback(owner, callback)`. Each step runs those callbacks, applies buoyancy, updates kinematic bodies and then advances PhysX. Cars render from the latest completed physics pose.

`physics.threaded` (default on) controls the worker; `physics.assist` lets the waiting thread help PhysX.

### The Physics component

[`Physics`](../source/world/components/physics.h) turns an entity into a body. `BodyType` selects the shape:

| Body type | Use |
| --------- | --- |
| `Box`, `Sphere`, `Capsule`, `Plane` | Primitive shapes |
| `Mesh`, `MeshConvex` | Triangle mesh (static) or convex hull from the entity's `Render` mesh |
| `Heightfield` | Terrain |
| `Controller` | Kinematic character controller with grounding, crouch and jump |
| `Custom` | A body provided by a factory; this is how vehicles are created (`BodyType.Vehicle` in Luau) |
| `Cloth` | A deformable sheet made from the entity's `Render` mesh; see [Cloth](#cloth) |

Settings include mass, friction, rolling friction, restitution, static or kinematic, center of mass and per-axis position and rotation locks. Forces and velocities are set through `ApplyForce`, `SetLinearVelocity` and `SetAngularVelocity`. Static colliders far from the camera can be streamed out (`distance_streaming`).

`friction` is the static coefficient, which holds a resting body in place. `friction_rolling` is passed to PhysX as the dynamic coefficient, which applies once the body slides. Set both to the same value for a single coefficient; a body with high `friction` and low `friction_rolling` holds on a slope until something nudges it and then keeps sliding.

A `Sphere` body takes its radius from the `Render` mesh's bounds, so it matches what is drawn (`standard_sphere` has radius 1 at scale 1).

### Example world

[`worlds/physics_example.world`](../worlds/physics_example.world) is a playground with one station per feature. It opens on a plaza with a sign post and a floor map, a coloured path leads to each station, and floating `Text3D` labels say what each exhibit does. Press play and walk around. Every experiment waits in its start pose behind a podium with a red button: look at the button from within 4 m, the podium gets an outline, and a left click plays the experiment. Clicking again resets it and plays it again.

| Station | What it shows |
| ------- | ------------- |
| Cloth | Flags, velvet curtains to walk through, a trampoline, a hammock, a tablecloth over a vase and a dust sheet over a statue; see [Cloth](#cloth). The buttons drop crates on the trampoline, a ball in the hammock and the two sheets again, and one unpins the flags, then hangs them back |
| Bounce and friction | Five balls dropped in front of a height board with `restitution` from 0 to 0.95, and four boxes on 25 degree ramps with friction from 0.02 (ice) to 0.9 (rubber) |
| Stacks and dominoes | A crate pyramid, a plank tower, and a domino chain that a ball rolling down a ramp sets off |
| Machines | Kinematic bodies moved by script that push whatever they touch: a rotating sweeper arm and a lift to ride up to a deck, each with a button that starts and stops it. A seesaw launches a light box when a heavy one lands on the other end |
| Ragdolls | Animated dummies with a `Ragdoll` component on a stage. Each press of the cannon button fires one ball at the next standing dummy, and once all have fallen the next press stands them back up |

In play mode, a plain **left click** presses the button you are looking at, **Alt + left click** grabs a body or a cloth, and holding the right mouse button with **Alt** and left clicking shoots a cube.

The companion script `resources/physics_example/scripts/physics_example.lua` (see [World companion scripts](scripting.md#world-companion-scripts)) spawns the dummies, drives the sweeper, the lift and the cannon, and runs the buttons. Its `experiments` table maps each podium under the `buttons` root to the bodies and cloths it owns, matched by name prefix. At the start of play it records the pose of those bodies and makes the ones that would otherwise fall or roll static, so nothing has already happened by the time you arrive. A press puts every body back, makes the held ones dynamic again and calls `ResetCloth` on the sheets. The script finds the button with `World.Pick` along the cursor ray, or the camera centre while the right mouse button is held, and outlines the podium with `World.SetHighlight`. To add an experiment, clone a podium, rename it and its `<podium>_button` child, and add a row to the table.

### Cloth

A `Cloth` body turns the vertices of the entity's `Render` mesh into particles, so any mesh works; a subdivided grid such as the 33 x 33 `cloth_grid_33` used by the example world gives smooth folds. `mass` is the mass of the whole sheet, spread over its particles. The cloth station of the [example world](#example-world) shows every use.

| Property | Meaning |
| -------- | ------- |
| `cloth_pin_mode` | Which vertices hold still and follow the entity. `Edge` pins the edge furthest along the pin direction (flag, curtain), `OppositeEdges` that edge and the one opposite (hammock), `Border` the whole outline (trampoline), `None` pins nothing so the cloth falls and drapes (tablecloth, dust sheet) |
| `cloth_pin_direction` | World direction that picks the pinned edge, `0 1 0` pins the top |
| `cloth_stiffness` | Resistance to stretching. It also sets the slack of the tethers that hold each free particle to its nearest pin, about 2% at 1 and 12% at 0 |
| `cloth_bending` | Resistance to folding. Around 0.3 for a flag: below about 0.1 a sheet in wind folds over itself |
| `cloth_damping` | Fraction of velocity lost over a 5 ms reference interval. The solver scales damping to each 1 ms step. |
| `cloth_iterations` | Solver passes per 1/120 s, scaled to each 1 ms step and rounded up, with a minimum of two |
| `cloth_wind_enabled` | Whether the world's wind blows it; air drag applies either way |
| `restitution` | How much of an impact the sheet gives back: 0.75 makes a trampoline, 0.05 a hammock |

Changing the pin mode or direction rebuilds the cloth. `ReleaseCloth` drops the pins and `ResetCloth` returns the sheet to its rest pose; the MCP exposes them as the `cloth_release` and `cloth_reset` component actions.

**Simulation.** `Physics::StepClothAll` updates all cloths in parallel before each 1 ms PhysX step. Each step applies wind and drag per triangle, integrates the particles (Verlet), and then solves stretch, bending and tether constraints and collisions together for several iterations. The main thread only uploads the new vertices. Do not move cloth back to a per-frame tick: bodies would run a frame ahead of the sheet and tunnel through it.

**Collisions.** A cloth collides with every PhysX shape that overlaps its bounds.
- Static and kinematic shapes push the cloth out.
- Each dynamic body that touches the cloth gets a proxy that falls inside the step and is pushed by the sheet, weighted by mass and by how taut the sheet is at the contact. The body then receives the velocity change that lands it where its proxy ended up, plus the cloth's `restitution` for impacts faster than 1 m/s.
- The player's character controller is treated as an 80 kg body (or its own `mass` when that is above 1 kg). It sinks into a trampoline, is thrown back out, counts as grounded while the cloth holds it (so it can jump), and takes the sheet's motion directly instead of adding pushes to its own gravity. Only cloth under its feet pushes back; a curtain gives way when the player walks into it.

**Grabbing.** In play mode, **Alt + left click** grabs the cloth at the point under the cursor, unless a dynamic body is nearer, which is grabbed instead. The nearest free particle follows the cursor and keeps its velocity on release. Pinned cloth cannot be pulled further than its tethers allow.

**Rendering.** The deformed vertices are written into the mesh in place every frame. Meshlet bounds, the LOD bounding box and the entity's bounding box are recomputed from the particles, so culling follows the cloth wherever it moves. The ray tracing acceleration structure is refit rather than rebuilt. A cloth renders with any material; for see-through fabric that bends what is behind it, use a glass material (see [Rendering](rendering.md#materials)).

From Luau, `Physics` has `Get/Set` pairs for `ClothStiffness`, `ClothBending`, `ClothDamping`, `ClothIterations`, `ClothWindEnabled`, `ClothPinDirection` and `ClothPinMode` (`ClothPinMode.Edge`, `OppositeEdges`, `Border`, `None`), plus `ReleaseCloth` and `ResetCloth`.

### Destruction

The [`Destructible`](../source/world/components/destructible.h) component turns any entity with a `Render` mesh and a `Physics` body into a real-time 3D Voronoi destructible backed by [`MeshFracture`](../source/geometry/mesh_fracture.h).

| Property | Meaning |
| -------- | ------- |
| `pattern` | Site distribution (`FracturePattern`): `Uniform` (concrete/stone chunks), `RadialGlass` (concentric impact spiderweb), `SplinterWood` (grain-aligned elongated splinters), `LayeredStone` (horizontal strata slabs) |
| `chunk_count` | Number of 3D Voronoi cells generated on fracture (4–64) |
| `impact_threshold` | Minimum collision energy required to damage or fracture the body |
| `health` | Cumulative impact energy the body absorbs before fracturing |
| `debris_mass` | Total mass distributed across shards by volume (0 derives mass from the intact body or material density) |
| `explosion_impulse` | Radial outward speed added to shards during explosive blasts (`ApplyExplosion` or `Fracture(..., true)`) |
| `inherit_velocity` | Fraction of impact velocity transferred into kinetic shards |
| `support_anchored` | When enabled, only cells within `damage_radius` of the hit detach; cells outside stay static until severed from the ground |
| `damage_radius` | World-space chipping radius around a kinetic impact for `support_anchored` objects (0 detaches the entire object) |
| `max_depth` | Fracture recursion depth: `1` for single fracture, `2` to allow large detached shards to sub-fracture on secondary high-energy impacts |
| `debris_lifetime` | Seconds before detached shards despawn (0 keeps debris until reset) |
| `interior_uv_scale` | Triplanar UV tiling for freshly exposed Voronoi interior fracture faces |
| `seed` | Deterministic Voronoi seed (0 derives a stable seed from the entity id) |

**How it works.** On fracture, [`MeshFracture`](../source/geometry/mesh_fracture.h) clips the source mesh triangles in parallel against sorted Voronoi bisector half-spaces (with a bounding-sphere early-out), caps each newly cut interior plane with watertight triangles and triplanar UVs, and packs all cells into a single shared resident `Mesh` submesh list. Each cell's PhysX convex hull is cooked in parallel via `Physics::CookConvexMeshFromPoints` with a 4% inward hull inset so tightly packed neighbors never interpenetrate on spawn, and transient debris rigid bodies cap `maxDepenetrationVelocity` at 2.2 m/s while skipping expensive swept CCD.

**Localized chipping vs. gravity collapse vs. explosions.**
- **Kinetic impacts** (`is_explosion = false`): on `support_anchored` entities, cells within `damage_radius` chip off locally with forward momentum transfer along the impact direction; remaining cells stay static. A connectivity pass (`mesh_fracture::FindUnsupportedCells`) checks whether every anchored cell still has a path to the ground; any cantilevered or upper piece cut off from support detaches cleanly under pure gravity with zero outward blast. `HasTopSupport()` and `GetStructuralIntegrity()` let scripts query whether a column or pier still carries load from base to top.
- **Explosions** (`Destructible::ApplyExplosion(origin, radius, force)`): applies a true radial shockwave to destructibles inside the blast sphere, sorted nearest-first.
- **Secondary fracturing** (`max_depth > 1`): large detached shards that strike the ground or another body above the secondary impact threshold cleave into smaller sub-shards.

**Runtime performance and reset.** Runtime shard meshes set `MeshFlags::PostProcessSkipCache` and `MeshFlags::PostProcessMeshletsScan`, and transient convex bodies bypass `cache/generated/<world>/` entirely so fracturing never performs synchronous filesystem I/O. Primary and secondary fractures are budgeted per frame (`max_primary_per_frame = 2`, `max_secondary_per_frame = 1`, debris cap `320` shards) with excess blast targets queued cleanly across subsequent frames. When an intact entity fractures, its original `Physics` actor is suppressed via `Physics::SetInstanceSuppressed(0, true)` so distance streaming cannot re-add the invisible static collider on top of live debris. Calling `Reset()` (or `Destructible::ResetAll()`) removes all transient shards, unsuppresses the intact collider, and restores the original mesh and transform immediately; the **Properties** inspector also exposes live integrity readout plus **Fracture Now** and **Reset Intact** buttons during play.

**Example world.** [`worlds/destruction_example.world`](../worlds/destruction_example.world) (companion script `resources/destruction_example/scripts/destruction_example.lua`) is a six-station proving ground. Press **LMB** (or **G**) to fire the active weapon, **1–4** to switch weapons (Iron Cannonball, Explosive Shell, Glass Buckshot, Wrecking Boulder), **T** to toggle 0.22× slow-motion, **R** to rebuild everything, and click or press **E** on any red podium button to trigger or reset its spectacle:

| Station | What it shows |
| ------- | ------------- |
| Glass Pavilion | `RadialGlass` spiderweb shatter panes, skylight and vitrines |
| Siege Breach Range | Anchored concrete (`Uniform`, `max_depth = 2`) and brick (`LayeredStone`) walls that take localized breach holes before upper sections collapse under gravity |
| Marble Colonnade | Four load-bearing `LayeredStone` pillars (`HasTopSupport()`); chipping a pillar leaves the roof standing, while severing pillars drops the unsupported architrave and cornice naturally under gravity |
| Wrecking Yard | Pendulum iron wrecking ball smashing a masonry wall, `SplinterWood` deck and timber crates |
| Explosive Bunker | Five explosive barrels triggering a timed `Destructible.ApplyExplosion` chain reaction inside a reinforced bunker |
| Obsidian Monolith | Drop hammer cleaving a heavy `max_depth = 2` monolith whose falling blocks shatter again on floor impact |

### Queries and contacts

- `PhysicsWorld::RaycastStatic`, `BoxCastStatic` and `SphereCast` for C++; `World.Raycast` for Luau.
- Contacts from all physics steps in the latest frame are available through `PhysicsWorld::GetFrameContacts()`. Vehicles install a contact observer for chassis impacts.
- [`physics_collision_policy.cpp`](../source/physics/physics_collision_policy.cpp) defines which groups (characters, vehicles, pedestrians, ragdolls) collide and report contacts.
- Large worlds rebase the PhysX origin around the camera ([`physics_scene_origin.h`](../source/physics/physics_scene_origin.h)).

## Vehicles

A vehicle is an entity with a `Physics` component of type `Custom`, backed by [`CarPhysics`](../source/car/car_physics.h), plus the [`Car`](../source/car/car.h) object that owns the entity hierarchy, player control, cameras, audio and effects.

### Simulation step

In full physics mode, [`car::Simulation::tick`](../source/car/car_simulation.cpp) updates the car once per **1 ms** scene step. The engine, drivetrain, suspension, tires and chassis share the same **1,000 Hz** clock.

1. **Input** smooths throttle, braking, steering and handbrake requests.
2. **Suspension** resolves tread contact, spring and damper forces, anti-roll bars, bump stops, bump steer, camber and toe.
3. **Powertrain** uses the torque curve to set average combustion work. For piston engines, the [crank model](../source/car/car_engine_dynamics.h) resolves cylinder pressure, piston and rod inertia, and ring and skirt friction over the angle swept in each step. The model also handles turbo boost, the clutch, manual or automatic gear changes, rev matching and open, locked or limited-slip differentials. In AWD cars, `center_diff_coupling` transfers torque from the faster axle to the slower one.
4. **Tires** use a physical brush model by default or [Pacejka MF 5.2](../source/car/car_pacejka.h) with combined slip. Cornering stiffness comes from tread stiffness and patch geometry and bends over with load through carcass twist (`tire_carcass_twist`). Tread rubber softens as it warms, so a cold tire is stiffer but grips less. The relaxation length follows the same load curve as the cornering stiffness. The pneumatic trail is the exact brush result, so the steering goes light before the grip peak.
5. **Chassis** forces include self-aligning torque, aerodynamic drag and downforce, ground effect, DRS and rolling resistance.
6. **Assists** apply ABS, traction control and stability control.
7. **Condition** tracks tire and brake temperatures, tire wear and pressure, brake fade, oil and chassis condition.
8. **Telemetry** records the step when logging is enabled.

PhysX then advances the chassis, wheels, suspension and engine block together. Four [spring-damper mounts](../source/car/car_engine_mounts.h) transmit engine reactions to the chassis. The block counts toward the car's curb mass. **F3 → Systems** shows cylinder pressure, piston friction and the travel and force at each mount.

Traffic in `VehicleSimMode::Cheap` uses the same 1 ms step with simplified motion and visual wheel rotation. Unoccupied parked cars can sleep. The [validation rig](../tools/car_validation/readme.md) also supports lower rates for controlled comparisons.
The player can enter and exit cars in play mode. `CarReset` returns the player car to its spawn point. `CarView` offers a speed-dependent chase camera, hood, interior and wheel views. Cameras attached to the car inherit engine vibration through the chassis. **Camera shake** controls the additional road, wind and head motion in [`car_camera_shake.h`](../source/car/car_camera_shake.h). Turning it off leaves the physical motion intact. **F3** or the gamepad touchpad opens the [driving panel](../source/car/car_hud.cpp).
### Defining a car

Cars are `.car` XML files, loaded by `car::load_car_file` in [`car_presets.cpp`](../source/car/car_presets.cpp) and validated by `validate_preset`. Every car owns a folder, `models/cars/<car>/`, holding `<car>.car` and, when the car has one, its body model (part of the downloaded project, not in Git). A `.car` file describes:

- `body`: the model, scale, orientation and parts to hide.
- `wheels`: wheel meshes and materials.
- Tuning sections for the engine, gearbox, differentials, suspension, tires, brakes, aerodynamics and mass.
- `packaging`: powertrain layout. When missing, `models/cars/packaging.xml` supplies estimates per car file.

The drivable car, with its paint, lights, exhaust and tire effects, is wrapped in a prefab that lives in the car's own folder next to its `.car` preset and model, `models/cars/ferrari_laferrari/ferrari_laferrari.prefab`. The showroom and driving playground use per-scene overrides.

To add a car:

1. Write `models/cars/<car>/<car>.car` with its tuning, and put its body model in the same folder.
2. Add a `packaging` section, or an entry in `models/cars/packaging.xml`.
3. Make a prefab for it (copy the existing one), or reference the `.car` from `RaceDriver`, `RouteDriver` or `Traffic`.
4. Validate it through the MCP bridge with `vehicle_validate` and `vehicle_dyno`, then drive it.

### Windshield water

Add one `<wiper>` inside `<body>` for each front blade, up to two. Set `glass` to the same windshield node for both and `arm` to the root of each moving assembly. The rain atlas skips the arms so water can run across their parked positions. The blades share the water on the pane and sweep it in declaration order.

Set `inner` and `outer` to the nodes that carry the ends of the rubber lip. Specify each contact point in metres relative to its node using `inner_x`, `inner_y`, `inner_z` and the corresponding `outer_*` attributes. The body script controls the linkage and speed. The simulation follows the two contacts between frames, pushes beads and film toward the leading edge, and lets the collected water merge and drain when the blade reverses.

The marked pane receives finer impacts for the same rainfall rate. Each bead deforms under gravity, vehicle acceleration and relative airflow before overcoming surface tension and sliding. Smaller beads sit deeper in the air boundary layer. Nearby impacts send a short capillary pulse through the film. Merging drops conserve mass and momentum, and thin trails break up into beads as they drain.

### Driving and cameras

The player enters and exits cars in play mode; `CarReset` returns the player car to its spawn point. Cameras (`CarView`): chase (GT7-inspired, speed-dependent), hood, interior and wheel. [`car_camera_shake.h`](../source/car/car_camera_shake.h) shakes them: gusts of wind push the chase camera, while the cameras in and on the car feel the engine, the road and the suspension. The engine part follows each car's cylinders, displacement, torque and redline, and the seat keeps most of it out of the interior camera. **Camera shake** in the driving panel turns it off. The driving HUD and telemetry panels are in [`car_hud.cpp`](../source/car/car_hud.cpp); **F3** (or the gamepad touchpad) toggles the telemetry HUD.

Hot brake rotors glow. `Car::TickBrakeGlow` gives each wheel its own copy of the rotor material and sets its emission from that wheel's simulated brake temperature, using the blackbody output of oxidised cast iron: nothing below 500 °C, a dull red around 650 °C (about 1 nit at 700 °C) and orange-red past 850 °C (about 75 nits at 900 °C). At physical brightness the glow is clear at dusk and night and faint in daylight. `car.brake_glow` scales it, 0 turns it off. Repeated hard stops rarely get past 450 °C; holding the brakes against full throttle does.

Engine sound is synthesized procedurally ([`car_engine_sound_synthesis.cpp`](../source/car/car_engine_sound_synthesis.cpp)), as is tire squeal. Rain beads on the paint, dirt and scratches accumulate on the body, and the camera lens gets wet ([`car_rain.cpp`](../source/car/car_rain.cpp), [`car_dirt.cpp`](../source/car/car_dirt.cpp), [`car_lens.cpp`](../source/car/car_lens.cpp)). Wet roads feed tire grip.

### Road races

A race meet is a drive-up entry point. Each course under the meet uses ordered anchors on the existing road network. The meet can sit in a parking area away from the grid.

1. Aim the editor camera at a stopping area. Right-click in the world hierarchy and choose **Race Meet**. Adjust the transform to place the entry point at ground level.
2. In Properties choose **Add sprint** or **Add circuit**. Rename the course to set its in-game title. Choose **Keep civilian traffic** for an open event. Project scripts can register additional course options.
3. Aim at a road and use **Append point at camera aim**. Start with a straight stretch for the grid. Add points in driving order along the desired branches. Move a point with the transform gizmo or delete it from the hierarchy. The green preview follows the road between points.
4. Use at least two points for a sprint or three for a circuit. Circuits return to the first point automatically. Allow space for the start and runoff margins specified by the project.
5. Save the world. Use [RoadRace](scripting.md#world-maps-and-road-races) in the companion script to select a course, start a grid and handle race results.

### AI

| Component | Behavior |
| --------- | -------- |
| `RaceDriver` | Spawns a grid of AI cars that race a closed spline circuit using a sampled racing line ([`racing_line.cpp`](../source/car/racing_line.cpp)) |
| `RouteDriver` | Drives from a start to an end point over the road network |
| `Traffic` | Populates the road network with ambient traffic |

AI driving is [`AiDriver`](../source/car/ai_driver.cpp): racing line following, skill, overtaking and following.

### Tuning from Luau

The `CarTuning` table and the vehicle methods on `Physics` expose parts, setup, service, wear and telemetry; see [Luau scripting](scripting.md#cartuning).

### Tools

- MCP: `vehicle_list`, `vehicle_get`, `vehicle_enter`, `vehicle_exit`, `vehicle_set_input`, `vehicle_telemetry`, `vehicle_validate`, `vehicle_dyno`, `engine_sound_capture`.
- [`tools/engine_sound`](../tools/engine_sound): offline renderer and spectrogram comparison for the engine sound synthesizer.
- [`tools/ai_driver/analyze_trace.py`](../tools/ai_driver/analyze_trace.py): summarizes AI lap traces.

## Input

[`Input`](../source/input/input.h) unifies keyboard, mouse, gamepads and steering wheels:

- `GetKey`, `GetKeyDown`, `GetKeyUp` with `KeyCode` covering keyboard, mouse buttons and gamepad buttons.
- Mouse position, delta and wheel; gamepad sticks and triggers; steering wheel steering, throttle and brake axes.
- Gamepad rumble and DualSense adaptive triggers, driven by the car (`GamepadDrivingFeedback`).
- `InjectKey` and `InjectMouseMotion` for automation (used by the MCP `input_inject` command).
