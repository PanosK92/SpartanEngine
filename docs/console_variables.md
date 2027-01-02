# Console variables

Console variables (cvars) are the engine's settings: renderer features, debug views, physics threading, weather effects. They are defined in C++, set from the console, Luau, the MCP bridge or a world file, and persisted to `settings/spartan.xml`.

## Declaring

A cvar is a static `TConsoleVar<T>` in a `.cpp` file ([`console_commands.h`](../source/commands/console/console_commands.h)); construction registers it. `T` is `int32_t`, `float`, `bool` or `std::string`.

```cpp
TConsoleVar<float> cvar_bloom("r.bloom", 0.04f, "bloom intensity", on_bloom_change);
```

The optional last argument is a callback run when the value changes. Read with `cvar_bloom.GetValue()` or `GetValueAs<bool>()`; expose it to other files with `extern TConsoleVar<float> cvar_bloom;` in a header.

By name, through the registry:

```cpp
ConsoleRegistry::Get().SetValueFromString("r.bloom", "0.1");
std::string value = ConsoleRegistry::Get().GetValueAsString("r.bloom");
```

## Setting

| From | How |
| ---- | --- |
| Editor console | `r.bloom` prints the value, `r.bloom 0.1` sets it |
| Renderer Options panel | Toggles and sliders for most `r.*` cvars |
| Luau | `Console.Set("r.bloom", "0.1")` (the value is a string), `Console.Get("r.bloom")` |
| MCP bridge | `cvar_get`, `cvar_set`, `cvar_list` |
| A world | `<ConsoleVariables><Variable name="r.bloom" value="0.1"/></ConsoleVariables>`, applied on load |
| `settings/spartan.xml` | Loaded at start-up, before the GPU device exists; saved on exit |

Cvars marked startup-only (most `debug.*`) take effect on the next launch.

### World-owned cvars

Some cvars belong to the world rather than the user, and are reset on every world load so one world does not inherit another's look:

- `r.atmosphere.mist_*`: reset to defaults, then set by the world's `ConsoleVariables` and saved with it.
- `r.fog.debug`: always reset to off.
- `r.watermark`: reset to off and not saved to `spartan.xml`. A world companion script can enable it for the current session.

## Reference

Grouped by subsystem. Each cvar's description string, shown in the console and the Renderer Options panel, is the authoritative documentation.

### Debug (`source/core/settings.cpp`)

| Cvar | Default | Purpose |
| ---- | ------- | ------- |
| `debug.validation_layer` | off | Graphics API validation (startup) |
| `debug.gpu_assisted_validation` | off | GPU-assisted validation (startup) |
| `debug.breadcrumbs` | off | GPU breadcrumbs for crash tracing (startup) |
| `debug.renderdoc` | off | RenderDoc integration (startup) |
| `debug.gpu_marking` | off | Debug markers for GPU captures (startup) |
| `debug.gpu_timing` | on | GPU timestamp queries for the profiler (startup) |
| `debug.shader_optimization` | on | Shader compiler optimizations |
| `debug.log_to_file` | off | Write `logs/log.txt` |
| `debug.steam` | off | Initialize Steamworks (startup) |
| `debug.d3d12_async_compute` | on | Real async compute queue on DirectX 12 |

### Renderer: lighting and global illumination

**Render Options → Lighting → Global Illumination** maps to these existing variables. Either path tracer takes precedence over the saved deferred settings.

| Selection | `r.ray_traced_gi` | `r.restir_pt` | `r.path_tracing` |
| --- | --- | --- | --- |
| Off | 0 | 0 | 0 |
| [Aether](rendering.md#global-illumination) | 1 | 0 | 0 |
| Split RC (D3D12, Vulkan or Metal) | 2 | 0 | 0 |
| ReSTIR PT | Unchanged | 1 | 0 |
| Reference Path Tracing | Unchanged | 0 | 1 |

Use `r.ray_traced_gi_debug` to inspect Aether's irradiance (1), probes (2), world cache (3) or ray hits (4). Set it back to 0 to return to normal lighting.

Split RC requires inline ray tracing and 32-lane waves. D3D12 uses DXR 1.1 and Shader Model 6.6 wave size control. Vulkan requires ray queries, full 32-lane compute subgroups, 14 dynamic storage buffer bindings and a storage buffer range of at least 256 MiB or 32 bytes per render pixel, whichever is larger. Metal uses hardware ray tracing.

Render Options → Lighting → Reflections controls specular GI independently of diffuse GI. `r.ray_traced_reflections` selects Off (0), Ray Traced (1) or Split RC (2) on supported GPUs. On GPUs without ray tracing, mode 1 appears as Screen Space and uses AMD FidelityFX SSSR with sky fallback. Start with `--no-ray-tracing` (D3D12) to see the second case. Split RC shares one field when selected for both GI and reflections. See the [Split Radiance Cascades reference implementation](https://github.com/entropylost/chandra).

**Ray tracing resolution** in Render Options → Lighting sets `r.reflection_quality` and `r.shadow_quality` together. The console can still set them apart. Auto (0) follows `r.rt_half_res`. Half scales both axes by approximately 0.707 to preserve the aspect ratio.

**Checkerboard** does the same for `r.ray_traced_reflections_checkerboard` and `r.ray_traced_shadows_checkerboard`. They trace only some of those pixels each frame and rebuild the rest. Both are on by default. When Auto lowers the resolution, they also need `r.rt_half_res_checkerboard`.

| Quality | Pixels | Reflection launch with checkerboarding | Shadow launch with checkerboarding |
| --- | --- | --- | --- |
| Quarter (1) | 25% | 1/8 | 1/16 |
| Half (2) | 50% | 1/4 | 1/8 |
| Full (3) | 100% | 1/2 | 1/4 |

At 1920 × 1200, Quarter reflections trace a 480 × 600 checkerboard launch and denoise at 960 × 600. The shadow checkerboard also retraces pixels along shadow edges, so its real ray count is higher than the launch size. Below Full it needs the NRD shadow denoiser whenever the sun casts shadows. Sequencer playback and export disable the reflection checkerboard.

**Denoiser** in Render Options → Lighting is one list: Off, NVIDIA NRD, AMD FidelityFX and, where the GPU supports it, NVIDIA Ray Reconstruction. The first three set `r.reflection_denoiser` (0, 1 and 2). Ray-traced shadows use NRD with any of them. Windows D3D12 and Vulkan builds default to NRD. GPUs without ray tracing use FidelityFX. Builds without NRD, including macOS, default to FidelityFX and switch an NRD selection to FidelityFX. Off stays off. The editor saves the denoiser and temporal stability settings independently of the upscaler. `r.fidelityfx_reflections_stability` controls the FidelityFX history weight (0.1 to 1, default 0.8).

NVIDIA Ray Reconstruction sets `r.ray_reconstruction 1` (default 0) and hands ray-traced reflections and shadows to DLSS. It needs DirectX 12 and the DLSS upscaler (`r.antialiasing_upsampling 4`), which the list selects with it. While it is active it traces every pixel and NVIDIA NRD cleans the reflections that move on screen, so the quality, checkerboard and reflection denoiser settings have no effect. ReSTIR PT keeps its own denoiser.

**Ray traced shadows** in Render Options → Lighting picks Off, Sun, Lamps, or Sun and lamps. It sets `r.ray_traced_sun_shadows` and `r.ray_traced_local_shadows`. Both default to 1 on ray-tracing devices. They control direct lighting and shadow visibility at indirect hits, including Split RC primary and multibounce hits. Each light still needs its Shadows flag. Changing either setting refreshes the field.

| Sun | Local | Direct lighting | Shadow rays at Split RC hits |
| --- | --- | --- | --- |
| 0 | 0 | Raster shadow maps | None |
| 1 | 0 | RT sun, unshadowed local lights | Sun |
| 0 | 1 | Unshadowed sun, RT local lights | Point, spot and area lights |
| 1 | 1 | RT shadows for both groups | Both groups |

Turning off one RT group leaves those lights unshadowed while the other RT group is on. With both off, Split RC samples the raster shadow atlas at primary and multibounce hits. The usual atlas range and capacity limits apply.

In deferred rendering, **Render Options → Lighting → Virtual shadow maps** enables cached sun shadows for opaque surfaces in the main mono view. Turn **Ray traced shadows** off first on devices with ray tracing. DirectX 12, Vulkan, Metal and WebGPU use the same [shadow pass](rendering.md#virtual-shadow-maps). Devices without shader clip distances keep using cascades and hide the checkbox.

| Command | Effect |
| --- | --- |
| `r.virtual_shadow_maps 1` | Enable virtual sun shadows. Set to `0` (default) for the ordinary raster atlas. |
| `r.virtual_shadow_debug 1` | Tint sunlight by clipmap level and alternate the shade of adjacent pages. |
| `r.virtual_shadow_debug 2` | Show reused pages in green and newly rendered pages in red. |
| `r.virtual_shadow_debug 0` | Restore normal shading (default). |

Split RC evaluates normal-mapped sun hits with roughness-dependent diffuse and GGX reflection, including conductors. The sun uses cloud transmission. Indirect sky lookups exclude the analytic sun disc. Local irradiance is converted to diffuse radiance with a single factor of 1/π.

Split RC GI bypasses screen-space ambient occlusion (CORTAO) without changing the saved `r.ssao` setting. C(−1) keeps the light measured in the first interval. It replaces the covered part of the transmitted light with the visible blocker's emission and diffuse reflection. Adaptive contact uses a 3×3 grid with edge repair. Full tests every pixel.

`r.split_rc.multibounce` selects Off (0), one saved hit per 4×4 block (1), Full (2) or Fine (3). Full and Fine blend the nearest secondary probe with a neighbour along the surface. Fine halves the secondary grid spacing and increases stationary updates from 128 to 256. For the bright Sponza courtyard, AgX Neutral (`r.tonemapping 5`) preserves more highlight detail at the authored manual exposure.

ReSTIR PT and Reference Path Tracing always test sun visibility. They follow `r.ray_traced_local_shadows` for direct connections to point, spot and area lights, including at indirect hits. Disabling these shadow rays keeps the lamps lit and preserves occlusion along indirect paths. Changing the switch restarts accumulation. The old `r.ray_traced_shadows` command sets both switches and reports 1 if either is on. Profiles and worlds with the old key initialize both groups. An explicit setting for one group takes precedence over that key. New saves use the independent keys.

Related controls include `r.ssao`, `r.rt_light_culling`, `r.restir_pt_async`, `r.restir_pt_emissive_pool`, `r.restir_pt_scale`, `r.restir_pt_reference`, `r.path_tracing_bounces` and `r.path_tracing_denoise`.

### Renderer: atmosphere

`r.atmosphere.mist_density`, `r.atmosphere.mist_height`, `r.atmosphere.ground_mist`, `r.atmosphere.mist_variation`, `r.fog.debug`. The legacy names `r.fog`, `r.fog.height`, `r.fog.ground` and `r.fog.variation` map to the mist cvars.

### Renderer: post-processing

`r.bloom`, `r.bloom_scatter`, `r.motion_blur`, `r.depth_of_field` (0 off, 1 a true lens, more exaggerates), `r.depth_of_field.blades` (0 round), `r.depth_of_field.squeeze` (1 spherical, above 1 anamorphic), `r.film_grain`, `r.chromatic_aberration`, `r.vhs`, `r.lens_rain`, `r.dithering`, `r.sharpness`, `r.tonemapping` (ACES, AgX, Reinhard, ACES Nautilus, Gran Turismo 7), `r.watermark`, `r.watermark_interval`.

### Renderer: resolution, upscaling and output

`r.antialiasing_upsampling` (none, FXAA, TAAU, XeSS, DLSS, FSR), `r.dlss_reactivity`, `r.frame_generation`, `r.resolution_scale`, `r.dynamic_resolution`, `r.variable_rate_shading`, `r.hdr`, `r.gamma`, `r.vsync`.

`r.frame_generation 1` uses the frame generation of the selected upscaler: DLSS, XeSS or FSR on DirectX 12, FSR on Vulkan. It does nothing with other anti-aliasing modes.

### Renderer: geometry and culling

`r.visibility_buffer`, `r.mesh_shaders`, `r.hiz_occlusion`, `r.hiz_depth_bias`, `r.gpu_lod`, `r.meshlet_cull_skinned`, `r.tessellation_gpu_driven`, `r.shadows_gpu_driven`, `r.foliage_impostors`, `r.tree_wind_cache_entries`.

### Renderer: grass and vegetation

`r.grass_specialized`, `r.grass_lod_pixels`, `r.grass_impostor_distance`, `r.grass_impostor_thin`, `r.grass_impostor_start`, `r.grass_track_radius`, `r.grass_track_recovery`, `r.vegetation_interaction_frequency`, `r.vegetation_interaction_damping`.

### Renderer: texture streaming

`r.texture_streaming`, `r.texture_streaming_budget_mb`, `r.texture_streaming_auto_budget`, `r.texture_streaming_upload_mb`.

### Editor overlays and debug views

Hover over the full performance overlay and click **%** to toggle CPU and GPU sampling. This controls `r.performance_usage`, which defaults to `1`. The full overlay and active profiler captures share a background sample every 500 ms. **Spartan** shows process usage and **System** includes all processes. CPU percentages use total logical CPU capacity on Windows, Linux and macOS. On Windows both GPU percentages refer to Spartan's busiest GPU engine. Missing counters are hidden in the overlay and blank in CSV captures. Set `r.performance_usage 0` to disable sampling.

`r.grid`, `r.transform_handle`, `r.transform_snap`, `r.transform_snap_translate`, `r.transform_snap_rotate`, `r.transform_snap_scale`, `r.selection_outline`, `r.entity_icons`, `r.volumes`, `r.performance_metrics`, `r.screenshot_ui`, `r.screenshot_exr`, `r.aabb`, `r.picking_ray`, `r.physics`, `r.ragdoll`, `r.wireframe`, `r.meshlet_visualize`, `r.cluster_visualize`, `r.cluster_visualize_cap`.

### World, physics, audio and game

| Cvar | Defined in |
| ---- | ---------- |
| `world.spatial_render` | `world/world.cpp` |
| `physics.threaded`, `physics.assist` | `physics/physics_world.cpp` |
| `terrain.deformation`, `terrain.deformation_softness`, `terrain.deformation_resistance`, `terrain.deformation_debug` | `world/terrain/terrain_deformation.cpp` |
| `ocean.wake`, `ocean.wake_strength`, `ocean.wake_damping`, `ocean.wake_depth` | `world/environment/ocean_wake.cpp` |
| `audio.ambience_volume` | `world/components/audio_source.cpp` |
| `car.dirt`, `car.dirt_moisture`, `car.dirt_airspeed`, `car.scratch` | `car/car_dirt.cpp`, `car/car_weather.cpp` |
| `car.brake_glow` | `car/car.cpp` |
| `game.tree_respawn_distance`, `game.tree_strength_scale` | `world/environment/breakable_trees.h` |
| `game.sign_respawn_distance` | `world/roads/breakable_signs.h`. Knocked down signs and delineators reset when both the original site and the loose sign are this far from the driver and camera. Default 150 metres, minimum 50. |
| `showroom.turntable_speed` | `car/car_hud.cpp` |

To list every registered cvar with its current value, use the MCP `cvar_list` command or search the source for `TConsoleVar`.
