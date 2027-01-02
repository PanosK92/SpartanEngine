# Rendering

The GPU-driven, bindless renderer supports hybrid deferred lighting, ReSTIR PT and a reference path tracer. It is written once in HLSL and C++ against the RHI, which has DirectX 12, Vulkan, Metal and WebGPU backends.

The public API is the `spartan::Renderer` static class in [`renderer.h`](../source/rendering/renderer.h). The whole frame is readable top to bottom in `Renderer::ProduceFrame()` in [`renderer.cpp`](../source/rendering/renderer.cpp).

## Files

| File | Contents |
| ---- | -------- |
| `renderer.cpp` | `Initialize`, `Tick`, `ProduceFrame`, draw call building, material and light upload, acceleration structure updates |
| `renderer_definitions.h` | `Renderer_Shader`, `Renderer_RenderTarget`, `Renderer_Buffer` enums, budgets and tonemapper/upscaler enums |
| `resources/renderer_resources.cpp` | Creation of every shader, render target, buffer and sampler. New shaders are registered here |
| `renderer_console_variables.cpp` | The `r.*` [console variables](console_variables.md) |
| `passes/geometry.cpp` | Culling, visibility pass, Hi-Z, material resolve (G-buffer), shadows, meshlets, grass |
| `passes/lighting.cpp` | Light clustering, deferred lighting, IBL, fog, flares, ReSTIR |
| `passes/sky.cpp` | Sky, atmosphere and cloud LUTs, volumetric clouds |
| `passes/ocean.cpp` | FFT ocean |
| `passes/terrain_deformation.cpp` | Dynamic terrain deformation |
| `passes/post.cpp` | SSAO, anti-aliasing and upscaling, the post-processing chain |
| `passes/editor.cpp` | Grid, gizmo lines, selection outline, icons, text |
| `resources/geometry_buffer.cpp` | The global vertex, index, meshlet and instance buffers |
| `materials/material.cpp` | Material properties and XML |
| `materials/ies_profile.cpp` | IES LM-63 photometric profiles |
| `decals.md` | [Design notes](../source/rendering/decals.md) for decals, vehicle dirt and paint scratches |

## The frame

Before recording, `Renderer::Tick` streams textures, uploads changed geometry and materials, rebuilds the draw call list and fills the frame constant buffer. `ProduceFrame` then records work on three queues (graphics, compute A, compute B) synchronized with timeline semaphores:

1. **Shader hot reload** applies any recompiled shaders.
2. **Compute A**: update ray tracing acceleration structures, assign lights to clusters, update sky and cloud LUTs.
3. If `r.path_tracing` is on, the **reference path tracer** prepares the sky, ocean when present, and volumetric fog, then traces camera paths and skips the hybrid pipeline below.
4. **Simulation passes**: wind field, vegetation interaction, terrain deformation (tire ruts), ocean wake, car rain, FFT ocean.
5. **Variable rate shading** image.
6. **Sky**.
7. **Geometry**, two-phase occlusion culling and visibility buffer:
   - Early cull against last frame's Hi-Z, **visibility pass** (`Pass_Visibility`) writing depth and a 32-bit `visibility_buffer` (encoding meshlet instance + triangle ID or impostor instance ID), build an early Hi-Z.
   - Late cull of what the early pass rejected against the new Hi-Z, late **visibility pass**, build the final Hi-Z.
   - Grass population and GPU-scattered grass, then **material resolve** (`Pass_Material_Resolve`): `visibility_classify` classifies 8×8 tiles into opaque, alpha-tested and impostor indirect dispatch lists (masking pixels already shaded by scatter-first grass), and three specialized compute dispatches reconstruct attributes with analytic screen-space derivatives and evaluate the shared `g_buffer.hlsl` material pipeline once per visible pixel. Tessellated geometry and skid marks draw onto the resolved G-buffer. Setting `r.visibility_buffer 0` (or running wireframe/vertices views, stereo XR or non-mesh-shader hardware) falls back to the legacy depth prepass + G-buffer raster pass.
8. **Hybrid lighting** computes ambient occlusion, shadows, deferred lighting, Aether global illumination (`r.ray_traced_gi`), image-based lighting, transparent lighting and reflections according to the hybrid settings.
9. **ReSTIR PT** (`r.restir_pt`) uses opaque and transparent G-buffer surfaces to initialize paths, resamples their direct and indirect contributions across frames and neighboring pixels, and composites the denoised lighting with visible emission and sky. Selecting this mode in Render Options bypasses the hybrid surface lighting passes. The saved hybrid settings apply again when switching back.
10. Cloud composition, light flares and volumetric fog follow surface lighting.
11. **Particles**.
12. **Anti-aliasing and upscaling**: TAAU, DLSS, XeSS or FSR. With DLSS on DirectX 12, Ray Reconstruction can also denoise ray-traced reflections and shadows in this step.
13. **Post-processing**: depth of field, motion blur, lens rain, auto exposure, bloom, tonemapping, then dithering, sharpening (CAS), film grain, VHS, chromatic aberration and the cinematic overlay.

With XR active, lighting through post-processing runs once per eye.

## GPU-driven, bindless design

The CPU does not loop over draws. It uploads data once and issues one indirect draw per pass.

- **Global geometry**: every mesh is appended to a single vertex buffer and a single index buffer, plus meshlet and instance buffers (`GeometryBuffer`). Shaders pull vertices from these buffers directly, bypassing the input assembler, and ray tracing reads the same data.
- **Per-draw data**: `Renderer::WriteDrawData` fills one bindless storage buffer with transforms, material index and flags (up to 32,768 draws). Push constants carry only pass parameters and an index.
- **Materials and lights**: `UpdateMaterials` and `UpdateLights` write `MaterialParameters` and `LightParameters` arrays. Material textures are one bindless texture array.
- **Culling**: compute shaders cull instances and meshlets (frustum, Hi-Z occlusion, backface cones) and write indirect arguments; the CPU issues indirect draws (`DrawMeshTasksIndirect` with mesh shaders when `r.mesh_shaders` is active, otherwise `DrawIndirect` with vertex pulling).
- **Visibility buffer and material resolve**: when `r.visibility_buffer` is active on the mesh-shader path, geometry is rasterized once in `Pass_Visibility` into `gbuffer_depth` and a 32-bit `R32_Uint` `visibility_buffer`. `Pass_Material_Resolve` then runs an 8×8 tile classifier (`visibility_classify.hlsl`) and three indirect compute resolve passes (`visibility_resolve.hlsl` for opaque, alpha-tested and impostor tiles) that compute homogeneous adjoint barycentrics and analytic UV/world/normal derivatives directly from `GeometryBuffer`, sharing `evaluate_gbuffer()` in `g_buffer.hlsl` with zero 2×2 pixel-quad overshading and no duplicate geometry pass.
- **Layouts**: CPU and GPU share structure definitions through [`data/shaders/shared_buffers.h`](../data/shaders/shared_buffers.h). Bindless register spaces are declared in `common_resources_bindless.hlsl`.

To add a pass, declare it in `renderer.h`, register its shader in `Renderer::CreateShaders()` and any render targets in `CreateRenderTargets()`. Implement it alongside related `Pass_*` functions in [`passes/`](../source/rendering/passes) and call it from `ProduceFrame`.

## RHI

[`source/rhi`](../source/rhi) abstracts the graphics API. The shared interface is `RHI_Device` (with plain POD capabilities via `RHI_Device::Caps()`), `RHI_Queue`, `RHI_CommandList` (pass setters, `CopyBuffer`, barriers and draw/dispatch), `RHI_Buffer`, `RHI_Texture`, `RHI_Shader`, `RHI_PipelineState` (with value enums `RHI_BlendMode`, `RHI_DepthMode`, `RHI_RasterizerMode`), `RHI_SwapChain`, `RHI_AccelerationStructure`, `RHI_Sampler` and sync types. Vulkan-only descriptor set caching lives in `rhi/vulkan/`. Typed renderer slot binding helpers (`Renderer::BindTexture`, `BindBuffer`, `BindConstantBuffer`, `BindAccelerationStructure`) live in `renderer_internal.h` so `source/rhi` stays independent of renderer enums. Each backend implements the RHI in its own folder:

| Backend | Folder | Shader path |
| ------- | ------ | ----------- |
| DirectX 12 | `d3d12/` | HLSL to DXIL with DXC; Agility SDK when present |
| Vulkan | `vulkan/` | HLSL to SPIR-V with DXC |
| Metal 4 | `metal/` | HLSL through DXC and the Metal Shader Converter |
| WebGPU | `webgpu/` | HLSL to SPIR-V with DXC, then WGSL with Tint; the browser reads a prebuilt WGSL cache, see [WebGPU and the web](webgpu.md) |

The backend is chosen at build time by the `API_GRAPHICS_*` define; [`implementation.h`](../source/rhi/implementation.h) maps it to backend headers. Only the selected backend folder is compiled.

Also in the RHI: `RHI_TextureStreaming` (mip residency within a memory budget), `RHI_VendorTechnology` (DLSS, XeSS and FSR upscaling, DLSS Ray Reconstruction, NVIDIA Real-time Denoisers), `RHI_FrameGeneration` (DLSS, XeSS and FSR frame generation).

## Shaders

All shaders are HLSL in [`data/shaders`](../data/shaders):

| Group | Files |
| ----- | ----- |
| Common | `common.hlsl`, `common_structs.hlsl`, `common_resources*.hlsl`, `common_vertex_processing.hlsl`, `common_culling.hlsl`, `shared_buffers.h` |
| Geometry | `depth_prepass.hlsl`, `visibility_classify.hlsl`, `visibility_resolve.hlsl`, `g_buffer.hlsl`, `meshlet_*.hlsl`, `impostor_mesh.hlsl`, `indirect_cull*.hlsl`, `instance_cull.hlsl`, `grass_*.hlsl` |
| Lighting | `light.hlsl`, `light_composition.hlsl`, `light_image_based.hlsl`, `light_cluster*.hlsl`, `shadow_*.hlsl` |
| Ray tracing | `rt_gi_*.hlsl`, `common_radiance_cache.hlsl`, `reflections_*.hlsl`, `ray_traced_shadows.hlsl`, `restir_*.hlsl`, `path_tracing.hlsl`, `nrd/` |
| Atmosphere | `sky/`, `fog*.hlsl`, `particles*.hlsl` |
| Ocean | `ocean/` |
| Post | `taau.hlsl`, `bloom.hlsl`, `auto_exposure.hlsl`, `local_exposure.hlsl`, `output.hlsl`, `amd_fidelity_fx/` |

Shaders compile asynchronously at start-up; compiled results are cached in `cache/`. They hot reload: edit a file (in the editor's **Shader Editor**, or externally followed by the MCP `shader_reload` command) and the new version is swapped in at the start of the next frame. ReSTIR shaders reload as a group and reset their history.

The engine reads shaders from `data/shaders/` beside the executable. Edits in a source checkout require no setup step. Packaged games ship their own copy.

## Lights

[`Light`](../source/world/components/light.h) supports **directional**, **point**, **spot** and **area** lights.

- **Physical units**: intensity in lux (directional) or lumens (point, spot, area), color from temperature in kelvin. Presets (`LightIntensity`) cover common bulbs through to stadium lights.
- **IES profiles**: spot lights can use an LM-63 profile for a measured beam, sampled from a shared atlas (up to 16 profiles) in direct lighting, volumetric fog and path tracing.
- **Shadows** use a raster atlas with per-light regions, optional [virtual shadow maps](#virtual-shadow-maps) for the sun and screen-space contact shadows. Ray-traced shadows replace the raster paths when enabled.
- **Clustered shading**: lights are assigned to a logarithmic-Z cluster grid on the GPU, so many local lights cost near-constant time per pixel.
- The directional light drives the sun, sky, time of day and clouds.

### Virtual shadow maps

In deferred rendering, turn **Ray traced shadows** off if available and enable **Virtual shadow maps** in Render Options → Lighting. This adds detail to direct sunlight on opaque surfaces in the main mono view. Local lights, transparency, fog, secondary views and indirect hits still use the ordinary shadow atlas. Cascades still render every frame to cover missing pages and distant surfaces.

1. [Page marking](../data/shaders/virtual_shadow_pages.hlsl) projects opaque depth into a world-aligned sun grid. Eight clipmap levels double the page width from 0.5 m to 64 m. Each level covers receivers out to twelve page widths. The final level fades into cascades at 768 m.
2. A wrapped directory maps world coordinates to 1,024 physical pages. Each page has a four-texel border. Near levels have priority when the pool fills.
3. Caster bounds contribute to a signature per requested page. Moving or removing a caster changes the affected signatures. Wind and skinning invalidate overlapping pages every frame. Rotating the sun or rebasing the depth origin resets the cache.
4. [Indirect depth draws](../data/shaders/depth_light.hlsl) clip casters to dirty pages, including their borders. [Deferred lighting](../data/shaders/virtual_shadow_sampling.hlsl) looks up the page and filters it with four comparison samples. Missing or incomplete pages use cascades.

| Backend | Interior per page | Depth pool | Requirement |
| --- | --- | --- | --- |
| DirectX 12 and Metal 4 | 128² | 4352² (72.25 MiB) | Vertex clip distances |
| Vulkan | 128² | 4352² (72.25 MiB) | `shaderClipDistance` |
| [WebGPU](webgpu.md#virtual-shadow-maps) | 120² | 4096² (64 MiB) | `clip-distances` |

The pool and roughly 4 MiB of draw data are additional to the ordinary atlas. A moving sun, dense animated foliage and large meshes spanning many dirty pages increase raster cost. To check reuse, hold the camera and sun still and set `r.virtual_shadow_debug 2`. Static pages turn green while newly drawn pages appear red. See the [console controls](console_variables.md) for both debug views and inspect `virtual_shadow_pages`, `virtual_shadow_clear` and `virtual_shadow_depth` in the GPU profiler.

## Global illumination

In **Render Options → Lighting → Global Illumination**, choose **Aether**, **ReSTIR PT** or **Reference Path Tracing** (`r.path_tracing`). Choose **Off** to use deferred lighting without Aether. Reflections, shadows and ambient occlusion remain independently adjustable in both deferred modes.

### How Aether works

Imagine standing in front of the center exhibit in [`lighting_example.world`](../worlds/lighting_example.world). A white block faces a red wall. The ceiling panel lights the wall, the wall reflects red light onto the block, and the camera sees a pink tint. Aether estimates that path in reverse, starting at the visible block.

```mermaid
flowchart TD
    A["Screen tile"] -->|Depth and normal| B["Probe on the white block"]
    B -->|64 rays over a hemisphere| C["Incoming light by direction"]
    C -->|Filter and project| D["Directional irradiance for nearby pixels"]
    D -->|Evaluate at the pixel normal| E["Diffuse lighting on the block"]
    C -->|Average for the surface normal| F["World-space radiance cache"]
    F -->|Reuse light at later ray hits| C
    F -.->|Fallback where probe coverage is weak| E
```

#### From a pixel to a light probe

1. **Choose a screen location.** [Probe placement](../data/shaders/rt_gi_probe_place.hlsl) starts with one sample per 16×16 tile of the render image. Near a silhouette, the nearest probes might all land on the background. Aether tests five points in each 8×8 subtile and adds a probe at the first one the existing probes cannot explain, so narrow ledges are covered too.
2. **Find the surface in 3D.** The depth buffer gives the distance needed to reconstruct the visible point. The geometric normal tells the probe which way to face. A floor probe looks up, a ceiling probe looks down and a wall probe looks into the room.
3. **Gather incoming light.** [Probe tracing](../data/shaders/rt_gi_probe_trace.hlsl) divides the outward hemisphere into 64 direction cells. More rays point near the surface normal, where light contributes most to diffuse shading. Each updated cell normally traces one ray. Where earlier rays alternated between a small emitter and its surroundings, Aether samples multiple parts of the cell and averages them. Rays can hit geometry outside the camera view.

#### What gets saved

| | Screen probes | World-space radiance cache |
| --- | --- | --- |
| Where | Points on currently visible surfaces, indexed by screen tile | Cells keyed by world position, distance level and dominant normal direction |
| What | Directional incoming light, hit distances, sky and emitter coverage, and filtered irradiance | Average bounced RGB lighting, direct lighting, sky openness, sample count and last update |
| How it is used | Nearby pixels evaluate lighting for their own normals | Later rays reuse light at their hits, including off-screen hits. The cache also helps fill gaps between probes |

[Probe filtering](../data/shaders/rt_gi_probe_filter.hlsl) combines measurements from nearby probes with compatible geometry. Nine spherical harmonic coefficients summarize how the light varies by direction. The shader evaluates them into a small texture so that two pixels with different normal-map directions can receive different lighting from the same probe.

The [world cache](../data/shaders/common_radiance_cache.hlsl) stores a simpler average for the surface orientation. Nearby cells are 25 cm across and grow with camera distance. When you turn away from the red wall, its screen probes can disappear while its cached lighting remains available. Entries can age out or be replaced. At a window edge, a direction that sees sky half the time contributes 50% sky visibility even if the other rays hit a nearby wall.

#### How another bounce reaches the block

A probe on the block sends a ray toward the red wall. At the hit, Aether combines the wall's emission, direct lighting and cached indirect lighting, using the wall's diffuse color to tint reflected light. If the cache already contains light from the ceiling panel, the probe receives that contribution without tracing the rest of the path again.

A rotating subset of probes traces an extra bounce at eligible hits. One in eight probes gets a chance to seed low-confidence cells. One in 32 continues refreshing populated cells. Filtered screen probes and reflection rays also update the cache. Repeated updates carry light farther through the room, so the effective bounce depth varies with coverage and time. A sudden change in lighting can take several frames to propagate.

[Integration](../data/shaders/rt_gi_integrate.hlsl) blends nearby probes that match each pixel's surface and adds short-range visibility for contact shadows. [Temporal accumulation](../data/shaders/rt_gi_temporal.hlsl) and [edge-aware filtering](../data/shaders/rt_gi_denoise.hlsl) reduce noise. Fast camera moves can briefly reveal uneven lighting where few samples are available.

#### How the light stays steady

- **Parked probes count their samples.** While the camera is still, each direction averages more rays the longer its probe stays in place. Once it has enough, it traces on only some frames.
- **Real changes shorten the average.** If most directions of a probe brighten or darken together, Aether treats it as a light change and reacts faster. Random noise cancels out across the directions and does not trigger this.
- **Cabins follow the light too.** A dashboard rides with the camera, so its probes, pixels, cache cells and denoised reflections would average light the car has already left. They use the same check, and [reflections](../data/shaders/nrd_unpack_reflections.hlsl) are limited to the range of the rays traced around the pixel in the current frame.
- **Tiny lamps are held back.** A bulb covers so little of a probe's view that a ray meets it once in hundreds. Those hits are limited by the lamp's apparent size, so they do not glow as blotches at night. Real light sources still light the scene, only the bounce light from small glowing meshes is weaker.
- **Pixels keep their history in motion.** When reprojection finds the same surface in the previous frame, its lighting is kept even during a fast pan. Poor matches shorten the history, and newly revealed pixels start again from their neighbors.

#### Inspect Aether

Select **Aether** first, then set [`r.ray_traced_gi_debug`](console_variables.md#renderer-lighting-and-global-illumination) in the console.

| Value | View | What to look for |
| --- | --- | --- |
| 0 | Normal lighting | Final shaded scene |
| 1 | Irradiance | Diffuse light before the receiving material's color is applied |
| 2 | Probe placement | Additional probes at silhouettes, thin objects and corners |
| 3 | Radiance cache | Lighting stored near visible surfaces |
| 4 | Ray hits | Orange for geometry hits and blue for sky misses |

### Comparing the three methods

Open [the lighting example](../worlds/lighting_example.world), which starts in **ReSTIR PT**. Keep the camera and exposure fixed, switch methods in the dropdown and allow the image to settle.

- **Aether** estimates indirect diffuse light for the deferred renderer. Look at the red and green tint on the white blocks in the center. Reflections and shadows have separate controls.
- **ReSTIR PT** (`r.restir_pt`) traces paths from the G-buffer and reuses samples across nearby pixels and frames. It handles direct light, diffuse bounces, glossy reflections and transmission together. The **Resolution** slider trades detail and noise for speed.
- **Reference Path Tracing** (`r.path_tracing`) progressively averages independent camera paths. Hold the camera still and watch the sample count rise. Disable **NRD denoised preview** where available to inspect the raw accumulation. **Max bounces** controls this tracer only.

The reference applies the [same fog and atmospheric scattering](../data/shaders/fog_camera.hlsl) as the other methods between the camera and the first visible surface. Sky rays receive local fog only because the sky already includes the atmosphere. Changing mist settings restarts accumulation. Secondary rays do not sample the fog volume.

Use the fins on the left to compare shadow edges and the spheres on the right to compare reflection width. Differences on the spheres also depend on the reflection pipeline, so the center exhibit is the clearest test of diffuse color transfer.

## From light to display

[`Light`](../source/world/components/light.cpp) converts the authored intensity before the renderer uploads it. Distances are in metres. The table shows the quantities before the common storage scale.

| Source | Authored quantity | Quantity used in shading |
| --- | --- | --- |
| Sun | Illuminance in lux above the atmosphere | Lux attenuated by atmospheric transmission at the surface |
| Point | Flux in lumens | Candela = lumens / (4π) |
| Spot | Flux in lumens | Peak candela = lumens / effective beam solid angle in steradians, including the soft edge or IES profile |
| One-sided rectangular panel | Flux in lumens | Luminance in nits = lumens / (π × area in m²) |

A 1,000 lumen point source emits about 79.6 candela in every direction. A surface facing it at 2 m receives 19.9 lux before shadows and range fading. A perfectly diffuse 18% grey card then sends about 1.14 nits toward the camera (`19.9 × 0.18 / π`). One nit is one candela per square metre. Electrical watts alone cannot tell you a bulb's output in lumens.

Lighting, emissive materials, reflections and bloom use linear Rec.709 RGB. Spartan divides photometric values by 683 for storage. The [meter](../data/shaders/auto_exposure.hlsl) and [output pass](../data/shaders/output.hlsl) each undo that scale when reading the scene. The meter writes a multiplier and leaves the scene untouched. Vendor upscalers temporarily rescale the image and reverse that step afterward.

## Camera

The [manual camera](../source/world/components/camera.cpp) uses `EV100 = log2(f_number² / shutter_seconds × 100 / ISO)`. The [automatic meter](../data/shaders/auto_exposure.hlsl) samples the pre-bloom scene on a fixed 128 × 72 grid. It averages each 2 × 2 patch in linear light so small gaps in foliage contribute to the surrounding shade. It favours the centre, downweights sky when depth is available and averages log luminance between the 50th and 90th percentiles.

In daylight the [fog pass](../data/shaders/fog_froxel.hlsl) supplies a reference from sunlight, clouds and sky. With ray-traced shadows or ReSTIR PT, 18 short rays in fixed directions above the camera check for solid cover, skipping alpha-tested leaves. Under a roof the reference has more influence, keeping exposure stable when a bright window enters the frame. Elsewhere the reference can shift the meter by at most 0.85 stops. With no probe the meter uses the image alone.

Adaptation tracks the environmental reference and allows up to one stop of fast adjustment around it. Set the camera's **Adaptation** to zero for an instant response. The adapted luminance L in nits gives `EV100 = log2(L × 100 / 12.5)`. Both camera modes use [the same saturation exposure](../data/shaders/shared_lighting.h), `1 / (1.2 × 2^EV100)`. Automatic mode limits the meter to 20,000 nits and the maximum multiplier to 0.30 before compensation. Adding one stop doubles the multiplier.

**Render Options → Colour grading → Local exposure** (`r.grade.local_exposure`, default 0.8) controls [edge-aware highlight and shadow recovery](../data/shaders/local_exposure.hlsl) on automatic cameras. Each eye builds a 32 × 18 × 16 bilateral grid from the scene before bloom. The [output pass](../data/shaders/output.hlsl) samples it once per pixel. Local correction starts when the filtered light level falls more than 2.5 stops below the adapted meter or rises more than 2.25 stops above it. This preserves ordinary contrast between sunlight and shade. Set the slider to zero to skip the grid and use global exposure alone. Manual cameras bypass both automatic adjustments.

The output pass applies camera exposure and the scene grade once. For the default [GT7 ICtCp operator](https://blog.selfshadow.com/publications/s2025-shading-course/pdi/supplemental/gt7_tone_mapping.cpp), relative white maps to 2.5 linear Rec.2020 framebuffer units (250 nits at 100 nits per unit). Highlights can exceed this input reference white.

- **SDR** uses the 250-nit curve and scales the result by 0.4. Conversion to Rec.709 and clipping to the destination gamut precede sRGB encoding. The headset uses a linear SDR intermediate and its sRGB target encodes on write.
- **HDR10** uses the monitor peak within 250–10,000 nits, then encodes absolute Rec.2020 luminance with ST 2084 (PQ). The desktop SDR white setting scales the UI independently. The shader also supports linear scRGB at 80 nits per unit.

Finite light ranges, approximate specular lobes, the compressed visible solar disc and indirect-light outlier limits remain real-time approximations. The direct sun uses its own illuminance.

## Materials

Materials are XML files ([`material.cpp`](../source/rendering/materials/material.cpp)): a `<Material>` root, one child element per property, and a `<textures>` block.

- **Core PBR**: color, roughness, metalness, normal, height (with optional tessellation), occlusion, emission, alpha cutoff and blending.
- **Extended**: clearcoat, anisotropy, sheen, subsurface scattering, index of refraction, absorption and thickness for transmissive and thin-walled surfaces.
- **Automotive paint**: metallic flakes, pearl, coat tint and iridescence, with presets (`MaterialPaintPreset`).
- **Mapping**: UV tiling and offset, world-space UVs.
- **Special surfaces**: terrain, grass blades, foliage and flowers with wind, water, roads and skid marks.

**Glass and transparent surfaces.** A material is transparent when its color alpha (`color_a`) is below 1.
- With `alpha_blend` off, the surface is glass: the background is refracted and gets a Fresnel reflection on top.
  - `ior` sets how strongly light bends: 1.5 for window glass, 1.33 for water.
  - `thickness` is the glass thickness in metres. Below 0.05 the surface is treated as a thin pane: light passes straight through and only the Fresnel reflection remains, so give anything that should visibly bend light at least 0.05 (the curtains in `physics_example.world` use 0.08).
  - `roughness` frosts what is seen through it, and `absorption` tints it with distance through the glass.
  - The normal map bends the refraction too; keep its strength low (around 0.1) unless a rippled, crinkled look is wanted.
  - A color texture multiplies the tint, so a dark texture makes dark glass.
- With `alpha_blend` on, the surface is simply blended, with no refraction.

Texture slots (`MaterialTextureType`): color, roughness, metalness, normal, occlusion, emission, height, alpha mask and a packed slot, four layers each. Source images are compressed (Compressonator) and mipmapped on the GPU (FidelityFX SPD) at load time rather than baked offline.

Create materials in the editor, with `Material.New()` in [Luau](scripting.md), or with the MCP `material_create` and `material_textured_create` commands.

## Upscaling and frame generation

Selected with `r.antialiasing_upsampling`: none, FXAA, TAAU, XeSS, DLSS or FSR. FSR 4 is chosen automatically on supported Radeon GPUs and FSR 3.1 elsewhere. Dynamic resolution (`r.dynamic_resolution`) and variable rate shading (`r.variable_rate_shading`) are independent of the upscaler.

Frame generation (`r.frame_generation`) uses the technology of the selected upscaler and presents one generated frame after every rendered one. It stays off with the other anti-aliasing modes.

| Upscaler | DirectX 12 | Vulkan |
|---|---|---|
| DLSS | DLSS frame generation | Not available |
| XeSS | XeSS frame generation | Not available |
| FSR | FSR frame generation | FSR frame generation |

NVIDIA pauses DLSS frame generation while the window is not focused.

DLSS Ray Reconstruction (`r.ray_reconstruction`, or Render Options → Lighting → Denoiser) denoises reflections and shadows with one NVIDIA model that also upscales. The model needs a still image to average the rays, so reflections still run through NRD: parts that hold still on screen show the traced rays, parts that move show the NRD result. Very smooth surfaces such as water and polished stone always show the rays. It needs DirectX 12, the DLSS upscaler and ray-traced reflections or shadows. ReSTIR PT and reference path tracing keep their own denoisers. It traces every pixel, whatever the ray tracing resolution is set to. If it cannot start, the engine logs a warning and uses the regular denoisers.

## Debugging

- The **Renderer Options** panel exposes every feature toggle and debug view.
- `r.meshlet_visualize` and `r.cluster_visualize` show meshlets and light clusters; `r.wireframe`, `r.aabb` and `r.physics` draw debug geometry.
- The **Texture Viewer** inspects any render target and mip.
- `debug.renderdoc`, `debug.breadcrumbs`, `debug.validation_layer` and `debug.gpu_marking` take effect on restart.
- **F12** saves a screenshot.
