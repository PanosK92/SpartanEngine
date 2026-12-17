# Lua scripting

Gameplay in Spartan is written in **Lua 5.4**, bound with sol2. There is one Lua state for the whole engine. All bindings are registered in [`source/scripting`](../source/scripting), which is the authoritative reference for anything not listed here.

There are two ways to run Lua:

- A **Script component** on an entity, for behavior that belongs to that entity.
- A **world companion script**, `resources/<world>/scripts/<world>.lua`, for world-wide setup and game flow.

For `worlds/game.world` use `scripts/game.lua` and keep game scripts under `scripts/`. Additional worlds use `resources/<world>/scripts/`. The example scripts ship in `project.7z`.

Script components can also run [visual scripts](visual_scripting.md): node graphs built in the editor that compile to Lua.

## Script components

Add a **Script** component to an entity and point its `file_path` at a `.lua` file (paths are relative to the project root, e.g. `resources/my_world/scripts/my_world_door.lua`). Right-clicking in the **Assets** panel and choosing **New Lua script** creates this template:

```lua
MyScript = {
    -- Values here will be exposed to component details.
    -- bMyValue = true,
    -- MyString = "Hello, World!",
}

-- Called once when the simulation starts.
function MyScript:Start(Entity)
end

-- Called once when the simulation stops.
function MyScript:Stop(Entity)
end

-- Called when the script component is removed from the entity.
function MyScript:Remove(Entity)
end

-- Called every frame before Tick. Useful to reset temporary states.
function MyScript:PreTick(Entity)
end

-- Called every frame. Main update function.
function MyScript:Tick(Entity)
end

-- Called when the entity is being saved.
function MyScript:Save(Entity)
    -- Return a table with any custom data to save
end

-- Called when the entity is being loaded.
function MyScript:Load(Entity, data)
    -- Restore data from the table returned by Save
end

return MyScript
```

The file **must return a table**. Every callback receives that table as `self` and the owning `Entity`.

| Callback | When |
| -------- | ---- |
| `Initialize(entity)` | When the component is added, and after a world load once saved values are applied |
| `Start(entity)` | When play starts |
| `PreTick(entity)` | Every frame while playing and not paused, before `Tick` |
| `Tick(entity)` | Every frame while playing and not paused |
| `Stop(entity)` | When play stops |
| `Remove(entity)` | When the component is removed |
| `Save(entity)` | On world save. Values in the returned table are stored on the component |
| `Load(entity, data)` | On world load, with the saved values |

Numbers, booleans and strings in the script table are shown in the inspector, saved as attributes on the `<script>` element, and restored on load. Use them as tunable parameters.

There are no collision callbacks. Query state from `Physics` or use `World.Raycast`.

### Reloading

**Reload** in the inspector or the Script Editor re-executes the file and replaces the table. It does not run `Start` again and does not re-apply saved values; stop and restart play to get a clean start. Companion scripts reload with the world.

### Errors

Every callback runs in protected mode. A Lua error is logged to the console with the callback name and entity id, and the engine carries on. `print(...)` writes to the console with a `[Lua]` prefix.

## World companion scripts

The engine looks for `resources/<world>/scripts/<world>.lua` when an additional world loads. For example, `physics_example.world` uses `resources/physics_example/scripts/physics_example.lua`. Top-level code runs before entity scripts and road generation. If the script returns a table, its callbacks run during play.

| Callback | When |
| -------- | ---- |
| `Start()` | First frame of play |
| `Input()` | After input polling, before simulation, including while paused. Starts after `Start` has run. |
| `Tick(dt)` | Every frame of play, `dt` in seconds |
| `Draw()` | After the world and player updates, including while paused |
| `Stop()` | When play stops |

```lua
local scene = {}

function scene:Start()
    self.elapsed = 0
end

function scene:Tick(dt)
    self.elapsed = self.elapsed + dt
end

function scene:Stop()
    print("Play time in seconds", self.elapsed)
end

return scene
```

Split large worlds into `<world>_<part>.lua` files loaded with `dofile`. If an entity in the world already uses the companion file as a Script component, it is not loaded a second time.

`resources/physics_example/scripts/physics_example.lua` is a small, self-contained companion script to read first. It moves kinematic bodies with `SetPosition` and `SetRotation`, fires a ball with `Physics:SetBodyTransform` and `SetLinearVelocity`, spawns animated ragdoll dummies, and records the dynamic bodies in `Start` so it can put them back later. It also shows how to make something clickable: `World.Pick` finds the podium button under the cursor, `World.SetHighlight` outlines it, and a left click resets and replays that experiment. The world is described in [Physics and vehicles](physics_and_vehicles.md#example-world).

`resources/navigation_example/scripts/navigation_example.lua` drives [`navigation_example.world`](../worlds/navigation_example.world), a top-down arena. It fixes the view with `World.SetActiveCamera`, spawns crowd agents with `Navigation:AddAgent` and lets them wander. A click on the floor sends every agent there and draws their `FindPath` routes with `Debug.DrawTriangle`. A click on an orange door opens or closes it and calls `Navigation:Refresh`, so the agents reroute. C releases a chaser that hunts the others, N toggles the navmesh overlay and R respawns.

`resources/multiplayer_example/scripts/multiplayer_example.lua` drives [`multiplayer_example.world`](../worlds/multiplayer_example.world), a server and client in one script. Run two instances and press play in both: H calls `Network.Host`, J calls `Network.Connect`. The server spawns a player for each `connected` event from `Network.Poll` and tells everyone with reliable `"spawn|id|x|z"` messages. Every peer clones the player template and adds a `NetworkSync` whose owner is that player's id. The owner moves its player with WASD and everyone else receives the transform. Space sends a pulse that the server relays to the other clients with `Network.Broadcast(data, true, peer)`. See [Networking](../source/network/README.md).

A few more small worlds each show one system from Lua, with the keys listed at the top of their scripts:

- [`ui_example.world`](../worlds/ui_example.world): game UI. `Hud` draws a health bar with a damage trail, prompts, a death screen and a Tab menu driven by the arrow keys. `Text3D:SetText` rewrites a score board, `Entity:SetActive` hides the 3D labels, and the training dummy's health bar is a cube scaled from one end.
- [`cinematic_example.world`](../worlds/cinematic_example.world): `Sequencer.Play`, `Stop`, `IsPlaying`, `GetTime` and `GetDuration` around a five-shot cutscene.
- [`roads_example.world`](../worlds/roads_example.world): `WorldSystems.SetLayeredRoads` at the top level of the script, and traffic placed with `Spline:GetTAtDistance`, `GetPoint` and `GetTangent`.
- [`weather_example.world`](../worlds/weather_example.world): eases `World` time of day, rain, clouds and wind between presets, and restores them in `Stop`.
- [`audio_example.world`](../worlds/audio_example.world): `AudioSource` playback, a moving source with Doppler pitch and a reverb `Volume`.
- [`particles_example.world`](../worlds/particles_example.world): `ParticleSystem:SetEmissionRate` fades and burst pulses.
- [`destruction_example.world`](../worlds/destruction_example.world): `Destructible` 3D Voronoi fracture patterns, structural support checks (`HasTopSupport`), timed `Destructible.ApplyExplosion` chains, weapon switching (1–4), slow-motion (`T`) and full scene reset (`Destructible.ResetAll`).

## API reference

The standard libraries `base`, `package`, `coroutine`, `string`, `math`, `table` and `io` are available.

### Math

| Type | Members |
| ---- | ------- |
| `Vector2`, `Vector3`, `Vector4` | Fields `x`, `y`, `z`, `w`. Operators `+ - * /`, unary `-`, `==`, `tostring`. Methods `Length`, `LengthSquared`, `Normalize`, `Normalized`, `Distance`, `DistanceSquared` |
| `Quaternion` | Fields `x`, `y`, `z`, `w`. `Quaternion.FromEulerAngles(pitch, yaw, roll)` in degrees, `Quaternion.FromLookRotation(direction, up)`, `Quaternion.Lerp(a, b, t)`, `Quaternion.Identity` |
| `BoundingBox` | `BoundingBox(min, max)`, `Intersects`, `Contains`, `Merge`, `GetClosestPoint`, `GetCenter`, `GetSize`, `GetExtents`, `GetVolume`, `GetMin`, `GetMax` |

### Global tables

| Table | Functions |
| ----- | --------- |
| `World` | `GetName`, `GetFilePath`, `GetBoundingBox`, `GetEntities`, `GetEntitiesWithTag(tag, prefix)`, `GetEntitiesLights`, `CreateEntity`, `RemoveEntity`, `GetEntityByName`, `GetEntityById`, `GetCameraEntity`, `SetActiveCamera`, `GetActiveCameraOverride`, `GetDirectionalLight`, `GetDaylightIlluminance`, `GetLightCount`, `GetAudioSourceCount`, `Raycast(origin, direction, max_distance)` returning `{ entity, position }` or `nil` |
| `World` (environment) | `Get/SetTimeOfDay`, `Get/SetWind`, `Get/SetPuddliness`, `Get/SetRain`, `Get/SetCloudCoverage`, `SetDateUtc`, `GetAirTemperature`, `GetRoadTemperature` |
| `WorldSystems` | [World configuration](#world-configuration) for populations, roads, traffic and materials |
| `WorldMap`, `RoadRace` | [World maps and road races](#world-maps-and-road-races) |
| `Input` | `GetKey(key)`, `GetKeyDown(key)`, `GetKeyUp(key)`, `GetMouseDelta`, `GetMouseWheelDelta`, `GetGamepadThumbStickLeft` |
| `Timer` | `GetDeltaTimeSec`, `GetDeltaTimeMs`, `GetDeltaTimeRealSec`, `GetDeltaTimeSmoothedSec`, `GetTimeSec`, `GetTimeMs`, `GetSimTimeSec`, `Get/SetTimeScale`, `Get/SetFPSLimit` |
| `Engine` | `IsEditorVisible`, `IsPlaying`, `IsPaused`, `Quit` |
| `Console` | `Set(name, value)` with the value as a string, `Get(name)`, for [console variables](console_variables.md) |
| `ResourceCache` | `LoadMesh(path, flags)` |
| `Sequencer` | `IsAvailable`, `Play(name, entity)`, `Stop`, `IsPlaying`, `GetTime`, `GetDuration` (editor builds) |
| `Hud` | Screen-space drawing, see below |
| `Debug` | `DrawLine`, `DrawTriangle`, `DrawCircle`: world-space overlays for one frame, see [Components](#components) |
| `Network` | `Host(port, max_clients)`, `Connect(address, port)`, `Disconnect`, `IsServer`, `IsClient`, `IsConnected`, `GetLocalId` (-1 offline, 0 server), `GetPeers`, `GetPingMs(peer)`, `Send(peer, message, reliable)`, `Broadcast(message, reliable, except)`, `Poll()` returning `{ type, peer, data }` events (`"connected"`, `"disconnected"`, `"failed"`, `"message"`), `ServerPeer` (0). Play mode only, see [Networking](../source/network/README.md) |
| `CarTuning` | Player car, parts, setup, service, wear, save and load, see below |

### Entity

| Area | Methods |
| ---- | ------- |
| Identity | `GetName`, `SetName`, `HasTag`, `GetTagValue(prefix)`, `GetObjectID`, `Clone`, `IsTransient`, `SetTransient` |
| Transform | `Get/SetPosition`, `Get/SetRotation`, `Get/SetScale`, the `...Local` versions, `Translate`, `Rotate`, `GetForward`, `GetBackward`, `GetRight`, `GetLeft`, `GetUp`, `GetDown` |
| Hierarchy | `GetParent`, `SetParent`, `GetChildren`, `HasChildren`, `GetChildrenCount`, `GetChildByName`, `GetChildByIndex`, `GetDescendantByName`, `GetDescendants`, `IsDescendantOf`, `ForEachChild(fn)`, `ForEachDescendant(fn)` |
| State | `IsActive`, `GetActive`, `SetActive`, `IsDynamic` |
| Components | `GetComponent(ComponentType.X)`, `AddComponent(ComponentType.X)`, `RemoveComponent(ComponentType.X)`, `GetAllComponents`, `GetComponentCount` |

`ComponentType` values reachable from Lua: `AudioSource`, `Camera`, `Light`, `Physics`, `Destructible`, `Render`, `Terrain`, `Volume`, `Script`, `ParticleSystem`, `Spline`, `Text3D`, `Animator`, `Ragdoll`, `Navigation`, `NetworkSync`. `GetComponent` returns the typed component or `nil`.

### Components

| Component | Highlights |
| --------- | ---------- |
| `Render` | `SetMesh(mesh or MeshType)`, `SetMaterial(material or path)`, `SetDefaultMaterial`, `GetMaterial`, `GetBoundingBox`, `SetFlag(RenderFlags, bool)`, `SetMaxRenderDistance`, `SetMaxShadowDistance`, `AddDecal(...)`, `ClearDecals` |
| `Physics` | Mass, friction, restitution, `Get/SetLinearVelocity`, `Get/SetAngularVelocity`, center of mass, `SetBodyType(BodyType)`, `SetStatic`, `SetBodyTransform(position, rotation)`, `IsGrounded`, cloth parameters. Vehicles add throttle, brake, steering, gears, wheel telemetry and assists |
| `Destructible` | `Get/SetPattern(FracturePattern)`, `Get/SetPatternIndex`, `Get/SetChunkCount`, `Get/SetImpactThreshold`, `Get/SetHealth`, `GetCurrentHealth`, `Get/SetDebrisMass`, `Get/SetExplosionImpulse`, `Get/SetInheritVelocity`, `Get/SetSupportAnchored`, `Get/SetDamageRadius`, `Get/SetMaxDepth`, `Get/SetDebrisLifetime`, `Get/SetInteriorUvScale`, `Get/SetSeed`, `IsFractured`, `GetActiveShardCount`, `GetStructuralIntegrity`, `HasTopSupport`, `Fracture(pos [, vel, radius, is_explosion])`, `Reset`. Static helpers: `Destructible.ApplyExplosion(origin, radius, force)`, `Destructible.ResetAll()`, `Destructible.GetTotalActiveShards()` |
| `Light` | Type, color, `SetTemperature` (kelvin), intensity in lux or lumens, range, angle, IES profile, area size, shadow and volumetric distances, `LightFlags`, `LightPreset` |
| `Camera` | FOV, near and far planes, exposure mode and auto-exposure settings, `CameraFlags` |
| `AudioSource` | `SetAudioClip(path)`, `PlayClip`, `StopClip`, `IsPlaying`, volume, pitch, loop, `SetIs3d`, `SetPlayOnStart`, mute, reverb settings |
| `Animator` | `Play(clip)`, `Stop`, `Pause`, `Resume`, `IsPlaying`, speed, loop, blend time, foot IK, `SetBoneEntitiesEnabled(bool)` |
| `Ragdoll` | `Activate`, `Wake`, `IsDead`, `IsFrozen`, `SetHitBodyEnabled(bool)`, `IsHitBodyEnabled` |
| `ParticleSystem` | Emission rate, lifetime, size, gravity, direction cone, colors, texture, bursts, effect load and save |
| `Spline` | `GetPoint(t)`, `GetTangent(t)`, `GetLength`, `GetTAtDistance(d)`, control points, road mesh generation |
| `Text3D` | Text, font, size, alignment, `GenerateMesh` |
| `Navigation` | `Get/SetEnabled`, `Get/SetDebugDraw`, `Refresh`, `ProjectPoint(pos)`, `FindPath(from, to)` (table of points or `nil`), crowd agents: `AddAgent(pos, speed)` returns an id or -1, `RemoveAgent`, `MoveAgent(id, pos)`, `WanderAgent`, `SetAgentSpeed`, `GetAgentPosition`, `GetAgentVelocity` |
| `NetworkSync` | `Get/SetNetworkId` (0 derives one from the entity id), `Get/SetOwner` (peer id, 0 is the server), `Get/SetInterpolate`, `IsLocallyOwned` |

`Debug.DrawLine(from, to, color)`, `Debug.DrawTriangle(a, b, c, color)` and `Debug.DrawCircle(center, radius, color)` draw world-space overlays for one frame, in edit and play. Colors are `Vector4`. Lift them slightly above surfaces or the depth test hides them. `navigation_example.lua` uses all of the above.

`Material.New()` creates a material: `SetProperty(MaterialProperty.X, value)`, `SetColor(r, g, b, a)`, `SetTexture(MaterialTextureType.X, path)`.

`ResourceCache.LoadMesh(path, flags)` returns a `Mesh`. `Mesh.GetDefaultFlags()` gives the import flags to start from, `GetRootEntity()` is the imported entity hierarchy, and `GetVertexCount` and `GetIndexCount` report its size. For several animated copies of one skinned model, call `mesh:InstantiateSkinned()` once per copy: it returns a new hierarchy that draws its own skinned instance. `Entity:Clone()` copies share one skinning palette and render a broken pose. Deactivate the template root, give each copy an `Animator`, and call `SetBoneEntitiesEnabled(false)` on it, as `physics_example.lua` does for its dummies.

### Enums

`KeyCode` (keyboard `A`–`Z`, `Alpha0`–`Alpha9`, `F1`–`F12`, modifiers, arrows, `Click_Left/Middle/Right`, gamepad `Button_South/East/West/North`, `DPad_*`, shoulders, sticks), `ComponentType`, `BodyType` (plus `BodyType.Vehicle`), `FracturePattern` (`Uniform`, `RadialGlass`, `SplinterWood`, `LayeredStone`), `WheelIndex`, `LightType`, `LightFlags`, `LightIntensity`, `LightIntensityUnit`, `LightPreset`, `CameraExposureMode`, `CameraFlags`, `MaterialProperty`, `MaterialTextureType`, `MeshType`, `MeshFlags`, `RenderFlags`, `Text3DAlignment`, `Intersection`.

### HUD

`Hud` draws in game-view pixels and is meant to be called from `Tick`:

| Function | |
| -------- | - |
| `GetSize()`, `GetMousePosition()` | Game view size and cursor, two return values each |
| `LoadFont(name, path)` | Registers a font for `Text` |
| `Rect`, `RectOutline`, `RectGradient`, `Line`, `Circle`, `Triangle` | Primitives |
| `Text(text, x, y, size, color, font, align, spacing)` | Returns the drawn width |
| `TextWidth(text, size, font, spacing)` | Measures text |

See `resources/ui_example/scripts/ui_example.lua` for an example.

### World configuration

Call these `WorldSystems` functions at the top level of the companion script. Each load starts with a fresh configuration.

- `SetAmbientWildlife(true)` enables populations registered with `SetWildlifePopulation(species, count, radius, tags)`. Supply a radius in metres and a list of habitat tags to restrict spawning, or omit both. Counts range from 0 to 12 per species.
- `SetMarinePopulation(species, settings)` accepts `asset`, `coastal` and `ocean` group counts, and optional `tag`, `radius` and `max_depth` habitat limits.
- `SetTrafficFleet(entries)` supplies up to 64 ordered slots for the Traffic component. Each entry names a `.car` preset in `file` and can set `r`, `g`, `b` and `metallic`. Repeat entries to weight the mix.
- `SetTreeWood(name_fragment, strength, stiffness, density, anchorage)` sets breaking strength and stiffness in Pa, density in kg/m³ and root anchorage in N·m/kg. The first matching fragment wins. Use an empty fragment last for a default.
- `SetRoadDetails(bool)`, `SetLayeredRoads(parent, material_dir, prefix)` and `SetBakedRoadTextures(directory)` configure road generation.
- `SetAmbientAtmosphere(bool)` enables local atmospheric effects. `SetPlayerModel(path)` selects a compatible player rig. `SetWatermarkText(text)` supplies the label shown when `r.watermark` is enabled.

### World maps and road races

Use `WorldMap.GetTitle()` for the optional world title and `GetFocus()` for the viewed entity and a driving flag. `GetBounds()` returns minimum and maximum XZ coordinates, all zero until terrain is ready. `SetOpen(bool)` manages pause and cursor capture. Check `IsOpen()` before drawing a full-screen view.

In `Draw`, call `WorldMap.DrawSurface(rect, center, up, scale, ui_scale, palette)`. Supply a HUD rectangle as `Vector4(x, y, width, height)`, two XZ vectors for the centre and up direction, and a scale in pixels per metre. The palette contains `Vector4` colours named `ocean`, `building`, `outline`, `main`, `road`, `muted` and `highlight`. After a successful draw, `Project(x,z)` and `Unproject(x,y)` use that projection. `DrawRoute(from, to, arrival_radius, ui_scale, colour)` takes two XZ vectors and returns the distance and whether a connected route was found.

For labels, `World.GetEntitiesWithTag(tag)` matches complete tags. Pass `true` as its second argument for prefix matching. `entity:GetTagValue(prefix)` returns the suffix of the first match or `nil`.

Use `RoadRace.SetCourseMargins(start, runoff)` to share timing lines with the editor. `AddEditorOption(tag, label, circuits_only)` exposes a course tag as a checkbox. On entry, call `RoadRace.Begin(course, options, grid)` with `gate_spacing` of at least one metre. The first grid entry represents the player. Additional entries can set a model, paint, grid offsets and AI settings. The script chooses laps, countdown, weather and traffic closures.

`GetStatus()` returns the phase, time, placing, lap and gate information, or `nil` when idle. Use `GetGate`, `Sample` and `CreateMarker` for transient visuals. `Recover()` returns to the previous gate, `ConsumeResult()` reads a finish once and `Leave(go_home)` ends the session.

### CarTuning

Operates on the player car, or on the entity passed as the first argument: `GetPlayerCar`, `GetName`, `IsOccupied`, `SetHeld`, `PlaceAt`, `GetStage`/`SetStage`/`GetStageMax` per part, `GetSetting`/`SetSetting`/`GetSettings`, `Service`, `GetDirt`, `Wash`, `GetTireWear`, `ReplaceTires`, `SetNitrous`, `GetStats`, `PreviewStats`, `Save`, `Load`, `ResetAll`.

Register a project's tuning rules once in its world script before loading saved setups.
The engine supplies a fresh copy of the stock specification to each evaluation.
Keep the callbacks deterministic so previews, installed parts and restored cars agree.

```lua
CarTuning.Configure({
    catalog = function(base)
        return {
            parts = { { key = "spring_kit", max = 1 } },
            settings = {
                { key = "front", label = "Front spring (Hz)", part = "spring_kit",
                  min_stage = 1, min = 1, max = 3, step = 0.1, field = "front_spring_freq" },
            },
        }
    end,
    apply = function(spec, stages, settings)
        if stages.spring_kit > 0 then
            spec.front_spring_freq = settings.front or 2
        end
    end,
})
```

The catalogue is read once per vehicle model load. A part can specify `excludes` with
another part's key or `replace_tires = true` to reset tread wear on a change.
Stage zero means stock. Only unlocked, explicitly set values appear in `settings`.
Use a preset `field`, a forward `gear` starting at 1 or a numeric `default` for
each setting's readout. Keep keys stable across releases since saves use them.
The engine checks the resulting gearing, preserves shift RPM and rebuilds the
vehicle. Physics steps use the resulting native values without calling Lua.

### Graphics menus

Use `Graphics.GetUpscalers()` to populate choices with `id` and `label`. Select by ID with `Graphics.SetUpscaler(id)`. Refresh `Graphics.GetRenderResolutions()` after changing upscaler or resizing the window. Each entry has `width` and `height`. Pass these to `Graphics.SetRenderResolution(width, height)` to choose a fixed internal size. This turns off dynamic resolution and the world's input height cap. The output window stays the same size.

Read the active values with `Graphics.GetUpscaler()` and `Graphics.GetRenderResolution()`. The latter also returns `requestedWidth` and `requestedHeight` before scaling. To restore an editor allocation, use `Graphics.SetRenderResolution(requestedWidth, requestedHeight, true)` and restore the previous scale, dynamic resolution and height cap. Check the boolean result of each setter. Query supported modes when opening the menu, since a query may wait for the render thread.

Check `Graphics.IsAetherSupported()` before using `Graphics.GetAether()` and `Graphics.SetAether(enabled)`. The setter selects deferred lighting, disabling both path tracers. VHS and motion blur use `Console.Set("r.vhs", "1")` and `Console.Set("r.motion_blur", "1")`. Use `"0"` to turn either off.

## Example: a spinning, bobbing pickup

```lua
Pickup = {
    spin_speed = 90.0,
    bob_height = 0.25,
}

function Pickup:Start(entity)
    self.origin = entity:GetPosition()
    self.time   = 0.0
end

function Pickup:Tick(entity)
    local dt  = Timer.GetDeltaTimeSec()
    self.time = self.time + dt

    entity:Rotate(Quaternion.FromEulerAngles(0.0, self.spin_speed * dt, 0.0))

    local position = Vector3(self.origin.x, self.origin.y + math.sin(self.time * 2.0) * self.bob_height, self.origin.z)
    entity:SetPosition(position)

    if Input.GetKeyDown(KeyCode.E) then
        print("picked up " .. entity:GetName())
        entity:SetActive(false)
    end
end

return Pickup
```

`spin_speed` and `bob_height` appear in the inspector and are saved with the world.

## Visual scripting

Scripts can also be built as node graphs in the editor's **Visual Script** window. A visual script is an ordinary `.lua` file: the graph is stored as XML in a comment block at the top, and the Lua generated from it follows. The Script component runs it like any other script, with no interpreter at runtime, and its variables show up in the inspector like the values in the example above. Every function in the API reference is also a node.

See **[Visual scripting](visual_scripting.md)** for the editor, the node library, variables and the tutorial world, `worlds/visual_scripting_example.world`.

## Running Lua from tools

The [MCP bridge](mcp.md) command `execute_lua` runs a snippet in the engine's Lua state (edit mode only), which is handy for testing bindings without writing a file.
