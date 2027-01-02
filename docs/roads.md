# Roads

A road is a [`Spline`](../source/world/components/spline.h) component: a curve through a few control points that builds its own mesh and collision. Move a point and the road follows. The same component also makes walls, fences, tubes and channels.

The fastest way to learn it is [`worlds/roads_example.world`](../worlds/roads_example.world): a small town with a ring road, four avenues and moving traffic. Four numbered signs around the central junction explain each step below.

## Building your first road

This works in edit mode, so stop the game first.

1. In the **World** panel, right click and choose **Create Empty**. Clear the selection first, or the new entity becomes a child of whatever is selected.
2. In **Properties**, press **Add Component** and choose **Spline**.
3. Under **Control points**, press **+ Add Point** at least twice. The first point lands on the entity, every next one 5 m further along X.
4. Click a point in the viewport and move it with the gizmo. The curve passes through every point.
5. Under **Generation**, set **Mode** to **Road**. The road appears, follows the terrain and rebuilds itself with every edit.
6. Drag a material onto the entity's Render component. The road keeps it when it rebuilds.
7. Ctrl+S saves the world.

A point every 30 to 50 m is enough for most roads. **Resample** spaces the points evenly and **Simplify** removes the ones the curve does not need. For a ring, turn on **Closed Loop** instead of placing the last point on the first.

The settings you will use most:

| Setting | What it does |
| ------- | ------------ |
| Profile | The shape that is built: Road, Wall, Tube, Fence or Channel |
| Width (Start) / Width (End) | Road width in meters, 8 by default. Different values taper the road |
| UV Tiling | How often the material repeats across and along the road |
| Sidewalks | Raised pavements on both sides, with their own width and curb height |
| Terrain Offset | How far the road sits above the ground it follows |

## Joining roads

Roads that only overlap stay separate meshes, with edge lines running across each other. To merge them into one junction, give the control points that meet the same tag:

1. Move the control points that should meet to the same spot. They must be within half a meter of each other.
2. Select each of those points and type the same tag in **Properties** > **Tags**. The tag must start with `road_node_`, for example `road_node_1`.
3. The roads are trimmed back and one shared surface fills the junction.

Two tagged points are enough. For a T-junction, tag the end of the side road and a point in the middle of the main road. Use a different tag for every junction.

## Fitting the ground

| Setting | What it does |
| ------- | ------------ |
| Conform to Terrain | The road follows the ground, sculpting included. Without a terrain it follows static collision |
| Grade Limit | Keeps slopes drivable. **Max Grade** is the steepest slope and **Max Cut** how deep the road may dig to stay under it |
| Carve Terrain | Shapes the ground to meet the road, with a slope on both sides |
| Embankment | Adds banks under a raised road. Above **Bank Max Height** it reads as a viaduct |

Conform, Grade Limit and Carve Terrain together suit a road across hills. For a bridge, turn Conform and Carve Terrain off and place the points at deck height. Moving or deleting a road gives the ground back its old shape.

## Surface and details

Any material works on a road. For layered asphalt with painted lines and shoulders, parent the roads to one entity and add this at the top level of the world's companion script:

```lua
WorldSystems.SetLayeredRoads("roads", "surfaces/island_roads/", "my_world")
WorldSystems.SetRoadDetails(true)
```

- `SetLayeredRoads` takes the name of the parent, a folder of road materials and a name prefix. It applies to splines directly under that parent and replaces their material.
- `SetRoadDetails` places guardrails, studs and warning signs from the shape of the road.

In play, vehicle impacts can uproot white delineator posts, chevrons, bend warnings and junction signs. The face and post fall together. Guardrails and traffic lights stay fixed. A sign returns when both its original spot and the fallen sign are at least 150 metres from both the player and the camera. Adjust this distance with `game.sign_respawn_distance` (minimum 50 metres).

To repeat props such as lamps or posts along a road, use the **Instancing** section: pick a template entity, set the spacing and the sideways offset, then press **Spawn**. A spline can also follow another one through **Source Spline**, for example a fence along the edge of a road.

Two tags control plants: `terrain_lawn` on a road's entity lets only grass grow there, and `terrain_no_scatter` keeps all plants off a mesh.

## Traffic

- [`SplineFollower`](../source/world/components/spline_follower.h) moves an entity along a spline without a script. The bus in the example uses it.
- A script can place cars with `Spline:GetTAtDistance`, `GetPoint` and `GetTangent`. The cars in the example do, and keep their distance.
- The `Traffic` component drives real vehicles on roads that use the Road profile.

## When something looks wrong

- **There is a line but no road.** Mode is still **Path**, or there is only one control point.
- **The road floats or is buried.** Turn on Conform to Terrain. If the ground is lumpy, add Carve Terrain.
- **Grass or ground pokes through.** Turn on Carve Terrain or raise Terrain Offset a little.
- **The junction does not merge.** Check that the tags match and start with `road_node_`, and that every road is in Road mode. The console prints `control points no longer coincide` when the points are too far apart.
- **My material disappeared.** `SetLayeredRoads` replaces the material of every road under its parent.

## From tools

The [MCP bridge](mcp.md) builds roads without the editor: `spline_create_road` makes one from a list of points, `spline_set_control_points` and `spline_reroute` change it, `spline_connect` links two road ends and `spline_decorate` adds sidewalks, lights and props. `spline_junction` only moves road ends to one point, add the `road_node_` tag with `entity_update` to merge them. `district_blockout` and `city_blockout` lay out whole street grids.

## Source

- [`source/world/components/spline.h`](../source/world/components/spline.h): the curve, the profiles, terrain fitting, junctions and instancing.
- [`source/world/roads/road_surface_layers.h`](../source/world/roads/road_surface_layers.h): layered asphalt, paint and shoulders.
- [`source/world/roads/road_details.h`](../source/world/roads/road_details.h): guardrails, studs and signs.
- [`source/world/roads/breakable_signs.h`](../source/world/roads/breakable_signs.h) handles vehicle impacts and resets.
