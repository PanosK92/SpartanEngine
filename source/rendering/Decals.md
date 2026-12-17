# Surface decals

Render components accept receiver-scoped decals through AddDecal and ClearDecals.
DecalParameters.world_to_decal maps world positions into a projector box [-1, 1].
Its +Z axis points out of the receiving surface. Color is linear RGBA; surface
contains roughness, relief in metres, random seed and grass-fibre fraction.
Kind 0 is a surface deposit; kind 1 is a procedural paint scratch with recessed
streaks and exposed metal. The kind occupies a previously reserved word, keeping
the 112-byte GPU record unchanged.
An optional source Material supplies albedo and normals. Alpha-tested source
materials use their alpha as an authored decal shape; other materials use the
procedural splatter mask. Use white tint and zero procedural relief for an authored
impact texture. Lua Render:AddDecal takes position, rotation, half_size, linear
RGBA Vector4 color, roughness, relief, seed, source_material (nil is allowed).
Lua Quaternion.FromEulerAngles takes three numbers: pitch, yaw, roll.

Projection is converted to receiver-local space at impact and transformed back
for rendering, independently of shared materials and mesh UVs. Depth and normal
rejection prevent opposite-side projection. Both raster geometry paths,
tessellation, ray-traced reflections and path tracing evaluate the deposits.
G-buffer material B stores deposit coverage, including clearcoat suppression.

## Height imprints

Use `Render:AddImprint(position, rotation, half_size, color, roughness, depth, material_path)`
for a fine depression on a terrain tile or an ordinary non-instanced mesh. The
projector's local +Z faces out of the surface. Local X and Y span the height
texture. With `Quaternion.FromEulerAngles(-90, 0, 0)` on horizontal ground,
U increases towards +X and V towards −Z. Project the same box onto each tile
that crosses a seam.

The material XML supplies a linear height map in slot zero. White leaves the
surface intact. Black recesses it by `depth` metres. Leave a white border.
The tint is linear RGBA and roughness applies to the bottom of the recess.
The shader shares the terrain rut ray march and derives the wall normals
from the height field. The effect is visual and leaves collision unchanged.
The call returns false for an unsupported receiver, invalid dimensions or
missing height map. `Render:ClearImprints()` keeps scratches and deposits.

## Vehicle spray

Every active drivable car automatically samples each grounded wheel's actual
contact actor. Terrain contacts use SampleSurface's dominant layer and the layer's
material. Roads do not sample terrain underneath them. Grass/moss, forest litter,
sand, rock/gravel, soil and snow produce different debris and dust. Terrain
wetness plus flow and deposition approximate damp hollows; standing-water depth
increases wetness.
This is a moisture proxy, not a rainfall or soil-water simulation.

Tread speed, contact load, hub velocity and sideways slip determine emission.
The GPU renders the plume from the trailing tread arc. Each wheel on the
occupied or last-driven car also supplies its launch velocity relative to the
car, tread width, surface material and contact normal. The GPU traces a sample
of the spray against the same six body and glass projections as the rain.

Each dirt texel holds a sqrt-encoded albedo, coverage, a wet-until time and
coarseness. A tracer impact stamps a core blot, satellite specks thrown along
the slide and, for dry clumps, a powder halo. The dust the tires raise settles
grain by grain on random paint texels, weighted toward low panels, the area
behind each wheel and faces in the wake. The g-buffer resolves each texel into
sub-texel grains (common_car_dirt.hlsl): wet slurry is dark and glossy, dry
crust pale and matte, glass turns opaque under it, and coverage strips the
clearcoat. Rain lifts sediment along each trail. Droplets carry it through
merges and leave a tide mark as they evaporate. A wash removes both the dirt
on the body and the sediment in the droplets while preserving scratches.

## Vehicle paint scratches

CarSurfaceEffects routes the physics contact to CarDirt::Scrape. The GPU
projects the stroke onto the rain atlas and records cut depth, groove
direction, strand density and rust. The stroke ploughs the dirt it meets into
berms, grit under it cuts deeper, cut texels hold more dirt and catch the rain drops,
and bare steel rusts while it stays wet. The g-buffer shades the cut as a pale hazed
clearcoat, then basecoat, primer and steel by depth, and resolves the strands into
grooves once they are larger than a pixel. A positive `car.scratch` value
sideswipes the right flank. Zero repairs the paint. Other cars use decals.

The surface textures stay on the GPU. The service menu, CarTuning.GetDirt()
and the vehicle_get fields dirt_coverage, paint_cut and paint_to_steel use
estimates based on wheel spray, dust, exposure and scrape area. They can
differ from the visible pixel coverage. The dirt_atlas field indicates
which car owns the simulation.

Chassis contacts use PhysX pre-solver relative point velocity (including angular
motion and the other body's velocity). Wheel/suspension contacts are excluded.
Contacts must exceed 1.2 m/s into the surface, or 1.5 m/s sliding with a loaded
contact. Closing impacts also accept zero-impulse CCD reports. The strongest of
four reported manifold points locates the mark, stored in contact-time actor
space so later physics steps cannot move the body away from it. The existing
body-mesh BVH finds the nearest triangle within 45 cm of that point, rather than
casting along the collision hull's normal (which can miss the curved bodywork).
Distances are measured in world metres even on scaled imported panels. Glass and
trim participate in the query, but only opaque paint-preset materials receive
scratches, including matte paint. Unready BVHs or missed panels skip that contact.

Sliding sets streak direction and length; stronger impacts widen the patch.
Marks alter color, roughness, normals and metalness and suppress clearcoat through
the existing coverage channel. At most one mark is added every 60 ms per car,
within the same 60-metre effects range as spray. They attach in receiver-local
space, remain through teleports, and clear on play stop or ClearDecals. Damage is
visual only: no dents or changes to vehicle handling.

For live verification, vehicle_get reports scratch_count separately from total
decal_count and lists each scratch's receiver, world position and outward normal.
Pause play, exit the car to release its chase camera, then use camera_set_view
and screenshot_take to inspect those positions without clearing the damage.

## Motion and reconstruction

Billboards retain their previous position and size and write unjittered motion
into the shared velocity target, including when clouds supply that target.
Transparency coverage contributes to the same rejection mask consumed by DLSS,
XeSS and TAAU. Linear and FXAA paths use the same particle simulation and rendering.
Geometry rejection follows object motion and previous surface depth, including
thin moving silhouettes such as side mirrors.

Vehicle debris uses its birth contact plane and ballistic gravity instead of the
generic smoke collision probes. Launch lift is capped at 2.2 m/s before random
spread; debris lives for 0.55 seconds. Emission and deposit tracing run within
60 metres of the camera; accumulated dirt remains when the car leaves that range.

## Budgets and lifecycle

- 48 decals per Render, including up to 16 scratches; 8,192 GPU decals per view.
  Scratches replace the oldest scratch at their limit.
- The occupied car accepts up to 256 wheel and contact commands per frame.
  The GPU keeps up to 131,000 droplets, their sediment and the surface maps.
  Erosion and rust visit a different sixteenth of the paint each frame.
- Body collision trees are built on a worker and shared by mesh and submesh.
  The contact system uses them to identify the material hit by a scrape.
  Spray uses the surface maps directly.
- Repeated draws and LODs share uploaded decal records; GPU uploads use frame rings.
- Deposits are transient, cleared on play stop, and not saved into authored worlds.
- Render:GetDecalCount and vehicle_get's decal_count report applied decals.
  ClearDecals provides a washing/reset hook.
- Rigid, non-instanced receivers are supported. Skinned attachment, per-instance
  decals, terrain tracks, physical layer thickness and washing
  gameplay are not implemented.
