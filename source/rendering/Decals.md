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

Each grounded wheel samples its contact actor. Heightfield tiles and streamed
detail meshes share the parent terrain's layers. Roads use their own surface
even where the terrain underneath carries grass. Grass, moss, forest litter,
sand, rock, gravel, soil and snow produce different debris and dust. Flow
and deposition approximate damp hollows. Standing water increases wetness.

Each loaded wheel on terrain samples the surrounding four cells. The CPU uses
the same layer scoring and painted masks as the scatter pass, then blends
normalized shares. The optional linear `particle_tint_r/g/b` attributes
provide the dry pigment for each layer. Missing tints use the surface type.
The CPU does not sample the renderer's fine grass clearings or parallax.

Rolling raises a low dust wake. The last three results of `GetWheelTreadState`
provide its tint, loose fraction and moisture to scripts for the slip plume.
Pavement produces pale rubber smoke. Loose surfaces throw clods and raise
colored dust even with cold tires. Grass also sheds short tumbling blades
which settle on contact. Wetness suppresses airborne powder while cuttings
and slurry still launch. Particles retain their birth and fade colors across
surface changes.

Signed tread speed, the steered axle, contact load, local tread wear and slip
work determine pickup and release. A locked wheel ploughs a low sheet and a
spinning wheel throws material up its trailing arc. Water depth at the patch
controls the fan of ballistic drops and the finer mist in the wake. The chase
camera uses the same loaded wheels to estimate lens impacts.

On the occupied or last-driven car, tread pickup traces through the contact
patch. The inner shoulder sprays toward the suspension. The outer shoulder
fans out before curling back in the wheel wake. Each trajectory stops at
the first triangle struck in the current pose, including the body, exposed
mechanicals, glass and all four wheel trees. Rigid meshes share local
collision trees with scratches. Deforming tyres use their live meshlets
and transfer hits to relaxed rubber using triangle barycentric coordinates.

The receiving mesh instance owns the marks in its local coordinates.
Overlapping hits build up a patch. A spatial hash lets each shaded pixel
visit only nearby candidates, checking part, orientation and depth before
applying them. The limit is 16,384 marks on the car and 2,048 per part.
Airborne dust alone leaves no coating.

Projects may supply 512 × 512 RGBA8 scans under
`surfaces/car_dirt/` with prefixes `dirt`, `mud` and `grass`. Each
`_color.png` contains sRGB albedo and linear AO. Each `_detail.png` contains
DirectX normal XY, roughness and height. Neutral layers cover missing sets.
The g-buffer traces relief through thick deposits at close range. Wet
slurry darkens and reflects light, then dries into a matte crust.

Clean wheel spray loosens deposits on the part it hits. Rain samples
deposits in rotation, testing weather exposure and tracing upstream against
the posed car along the relative rain direction. Only unobstructed,
rain-facing marks get wet and erode. The six exterior projections used for
water and paint damage can receive beads and suspended silt from these
impacts when the surface agrees in depth and orientation. Rivulets move
silt across this atlas and leave tide marks as they evaporate. A service
wash removes marks and suspended sediment while preserving scratches.

## Vehicle paint scratches

CarSurfaceEffects routes the physics contact to CarDirt::Scrape. The GPU
projects the stroke onto the rain atlas and records cut depth, groove
direction, strand density and rust. The stroke ploughs atlas sediment into
berms, grit under it cuts deeper, cut texels hold more silt and catch the rain drops,
and bare steel rusts while it stays wet. The g-buffer shades the cut as a pale hazed
clearcoat, then basecoat, primer and steel by depth, and resolves the strands into
grooves once they are larger than a pixel. A positive `car.scratch` value
sideswipes the right flank. Zero repairs the paint. Other cars use decals.

The service menu, CarTuning.GetDirt()
and the vehicle_get fields dirt_coverage, paint_cut and paint_to_steel use
estimates based on wheel spray, rinsing, exposure and scrape area. They can
differ from the visible pixel coverage. The dirt_atlas field indicates
which car owns the simulation. The positive `car.dirt` authoring command
previews the exterior atlas independently of driving contacts.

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

Vehicle debris uses ballistic gravity and its birth contact plane. Loose
clods live for 0.95 seconds and cuttings for 1.45 seconds. The car carrying
the dirt simulation stays active beyond the 60 metre traffic effects range.

## Budgets and lifecycle

- 48 decals per Render, including up to 16 scratches; 8,192 GPU decals per view.
  Scratches replace the oldest scratch at their limit.
- The occupied car accepts up to 256 wheel and contact commands per frame.
  The GPU keeps up to 131,000 droplets, their sediment and the surface maps.
  Erosion and rust visit a different sixteenth of the paint each frame.
- Body collision trees are built on a worker and shared by mesh and submesh.
  Scrapes, spray impacts and rain occlusion use the current pose of each part.
- Repeated draws and LODs share uploaded decal records; GPU uploads use frame rings.
- Deposits are transient, cleared on play stop, and not saved into authored worlds.
- Render:GetDecalCount and vehicle_get's decal_count report applied decals.
  ClearDecals provides a washing/reset hook.
- Generic decals support rigid, non-instanced receivers. Vehicle wheel
  deposits also support deforming tire meshes.
