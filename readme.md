<p align="center">
  <img src="data/textures/banner.bmp" alt="Spartan Engine" width="100%"/>
</p>

<h3 align="center">AAA-scale worlds, full source access.</h3>
<p align="center"><i>Started before AI and developed alongside me while in the game industry.</i></p>

<p align="center">
  <a href="https://github.com/PanosK92/SpartanEngine/actions"><img src="https://img.shields.io/github/actions/workflow/status/PanosK92/SpartanEngine/workflow.yml?branch=master&style=for-the-badge&label=build&labelColor=161b22" alt="Build Status"></a>
  <a href="https://discord.gg/TG5r2BS"><img src="https://img.shields.io/discord/677302405263785986?style=for-the-badge&logo=discord&logoColor=white&label=discord&color=5865F2&labelColor=161b22" alt="Discord"></a>
  <a href="https://github.com/PanosK92/SpartanEngine/stargazers"><img src="https://img.shields.io/github/stars/PanosK92/SpartanEngine?style=for-the-badge&logo=github&color=e3b341&labelColor=161b22" alt="Stars"></a>
  <a href="https://github.com/PanosK92/SpartanEngine/blob/master/license.md"><img src="https://img.shields.io/badge/license-Spartan_Engine-2f81f7?style=for-the-badge&labelColor=161b22" alt="License"></a>
</p>

<p align="center">
  <a href="https://github.com/PanosK92/SpartanEngine/releases"><img src="https://img.shields.io/badge/Download-2f81f7?style=for-the-badge&logo=github&logoColor=white" height="34" alt="Download"></a>&nbsp;
  <a href="docs/readme.md"><img src="https://img.shields.io/badge/Documentation-21262d?style=for-the-badge" height="34" alt="Documentation"></a>&nbsp;
  <a href="https://github.com/PanosK92/SpartanEngine/wiki"><img src="https://img.shields.io/badge/Wiki-21262d?style=for-the-badge" height="34" alt="Wiki"></a>&nbsp;
  <a href="https://discord.gg/TG5r2BS"><img src="https://img.shields.io/badge/Discord-21262d?style=for-the-badge&logo=discord&logoColor=white" height="34" alt="Discord"></a>&nbsp;
  <a href="https://x.com/panoskarabelas"><img src="https://img.shields.io/badge/X-21262d?style=for-the-badge&logo=x&logoColor=white" height="34" alt="X"></a>&nbsp;
  <a href="https://panoskarabelas.com/"><img src="https://img.shields.io/badge/Website-21262d?style=for-the-badge" height="34" alt="Website"></a>
</p>

<br/>

<table align="center">
  <tr>
    <td align="center" width="160"><h2>12</h2><sub>YEARS IN DEVELOPMENT</sub></td>
    <td align="center" width="160"><h2>1</h2><sub>ENGINEER</sub></td>
    <td align="center" width="160"><h2>600+</h2><sub>ENGINEERS ON DISCORD</sub></td>
    <td align="center" width="160"><h2>1,000 Hz</h2><sub>VEHICLE SIMULATION</sub></td>
  </tr>
</table>

<table align="center">
  <tr>
    <td align="center" colspan="4"><sub><b>PLATFORMS</b></sub></td>
    <td align="center" colspan="4"><sub><b>GRAPHICS APIS</b></sub></td>
  </tr>
  <tr>
    <td align="center" width="95"><img src=".github/images/platforms/windows.svg" height="30" alt=""/><br/><sub>Windows</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/linux.svg" height="30" alt=""/><br/><sub>Linux</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/apple.svg" height="30" alt=""/><br/><sub>macOS</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/web.svg" height="30" alt=""/><br/><sub>Web</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/directx.svg" height="30" alt=""/><br/><sub>DirectX 12</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/vulkan.svg" height="30" alt=""/><br/><sub>Vulkan</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/metal.svg" height="30" alt=""/><br/><sub>Metal</sub></td>
    <td align="center" width="95"><img src=".github/images/platforms/webgpu.svg" height="30" alt=""/><br/><sub>WebGPU</sub></td>
  </tr>
</table>

<br/>

## Overview

Spartan combines a GPU-driven C++ renderer with a 1,000 Hz vehicle simulation. Stream terrain and vegetation as you drive, build roads with splines and light the scene with real-time ray tracing.

The editor includes tools for building and shipping games.

<table>
  <tr>
    <td align="center" width="20%" valign="top"><b>Editor</b></td>
    <td align="center" width="20%" valign="top"><b>Luau and visual scripting</b><br/><sub>code or node graphs for gameplay</sub></td>
    <td align="center" width="20%" valign="top"><b>Standalone runtime</b></td>
    <td align="center" width="20%" valign="top"><b>Game builder</b><br/><sub>packages a world into a distributable game</sub></td>
    <td align="center" width="20%" valign="top"><b>Steam</b><br/><sub>achievements, stats and rich presence</sub></td>
  </tr>
</table>

The [example worlds](worlds/readme.md) include a driving playground, path-traced interiors, a car showroom and a real-time character study. Spartan’s rendering technology ships in **Godot Engine** and **S.T.A.L.K.E.R. Anomaly**, it features in a **published programming book**, and more than **600 engineers** follow its development on Discord.

> [!IMPORTANT]
> **Built for veterans.** Spartan is one engineer's engine, so there is no support queue and no one-to-one help. There is [documentation](docs/readme.md), a [Luau scripting guide](docs/scripting.md) and a codebase written to be read. If you are a high-agency engineer who can take it from there, you can ship with it.

## I’m building a game with Spartan

It’s an **open-world racing game** set on the Greek island of **Zakynthos**. If you’ve used Spartan before, you might remember the island as one of the editor’s default worlds. It’s grown into a **separate, private project** that I’m developing on my own. The game and its assets are no longer included in the engine download.

<table>
  <tr>
    <td width="50%"><a href=".github/images/showcase_island_drive.jpg"><img src=".github/images/showcase_island_drive.jpg" width="100%" alt="Chase view of an orange Ferrari rounding a bend in the Zakynthos countryside"/></a></td>
    <td width="50%"><a href=".github/images/showcase_island_cockpit.jpg"><img src=".github/images/showcase_island_cockpit.jpg" width="100%" alt="View from the Ferrari’s cockpit down a sunlit street in Zakynthos"/></a></td>
  </tr>
</table>

Both screenshots come straight from the game running in Spartan. Follow my work on [GitHub](https://github.com/PanosK92) or [X](https://x.com/panoskarabelas), or [join the Spartan Discord](https://discord.gg/TG5r2BS) to talk about the game and the engine.

## Showcase

<table>
  <tr>
    <td colspan="2"><a href="https://panoskarabelas.com/engine/live/"><img src=".github/images/showcase_metahuman_close.jpg" width="100%" alt="Studio portrait of a dark-haired man with short stubble and brown eyes, softly lit against a dark blue backdrop. Run the real-time character demo in your browser."/></a></td>
  </tr>
  <tr>
    <td colspan="2" align="center"><sub><b>SKIN</b> &nbsp;·&nbsp; Christensen-Burley subsurface scattering, dual-lobe skin specular, 4K micro-pores, 3D stubble, Marschner hair and refractive eyes</sub><br/><b><a href="https://panoskarabelas.com/engine/live/">▶ Click to run it live in your browser</a></b> <sub>(WebGPU, recent Chrome or Edge)</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src=".github/images/showcase_farmhouse.png" alt="A farmhouse at blue hour with warm light spilling onto the porch and a border collie beside the gate"/></td>
    <td width="50%"><img src=".github/images/showcase_ferrari.jpg" alt="Red LaFerrari on a mirror-black turntable ringed with red light, with the glowing Ferrari sign reflected in the floor"/></td>
  </tr>
  <tr>
    <td align="center"><sub><b>FARMHOUSE</b> &nbsp;·&nbsp; Blue hour on a corn farm in my second game, currently in development. This scene isn't one of Spartan's default worlds.</sub></td>
    <td align="center"><sub><b>SHOWROOM</b> &nbsp;·&nbsp; LaFerrari on a mirror-black turntable inside a dark architectural atelier</sub></td>
  </tr>
  <tr>
    <td><img src=".github/images/showcase_sponza.jpg" alt="Sponza atrium with red, teal and green drapes hanging between stone arches and sunlight across the floor"/></td>
    <td><img src=".github/images/showcase_liminal.jpg" alt="Empty carpeted office with patterned yellow wallpaper and fluorescent ceiling panels, opening onto more rooms"/></td>
  </tr>
  <tr>
    <td align="center"><sub><b>SPONZA</b> &nbsp;·&nbsp; ReSTIR path tracing, no light probes, no bake</sub></td>
    <td align="center"><sub><b>LIMINAL OFFICE</b> &nbsp;·&nbsp; procedural and streamed, path traced, no bake</sub></td>
  </tr>
  <tr>
    <td><img src=".github/images/showcase_particles.jpg" alt="Brick foundry courtyard at sunset with a roaring fire, arc sparks and steam reflected in the polished concrete floor"/></td>
    <td><img src=".github/images/showcase_ocean.jpg" alt="Motorboat moored beside a wooden pier with a crane, floating over clear green water with sunlight rippling on the seabed"/></td>
  </tr>
  <tr>
    <td align="center"><sub><b>FOUNDRY</b> &nbsp;·&nbsp; fire, sparks, steam and snow, each effect on its own switch</sub></td>
    <td align="center"><sub><b>OPEN OCEAN</b> &nbsp;·&nbsp; FFT waves, underwater caustics, buoyant cargo and a boat you can drive</sub></td>
  </tr>
</table>

<p align="center"><sub>All real-time captures. Every world is fully simulated: walkable, interactive and drivable.</sub></p>

## Features

<table>
  <tr>
    <td width="33%" valign="top" align="center"><h3>Open-world streaming</h3><sub>Stream terrain tiles, vegetation and road geometry as the camera moves.</sub></td>
    <td width="33%" valign="top" align="center"><h3>No bake, one draw</h3><sub>Aether global illumination, ReSTIR path tracing, hardware RT reflections & shadows, and GPU-driven virtualized geometry in a single indirect draw per pass.</sub></td>
    <td width="33%" valign="top" align="center"><h3>1,000 Hz simulation</h3><sub>PhysX advances the engine, suspension, tires and chassis together every millisecond.</sub></td>
  </tr>
</table>

<p align="center"><sub>Expand a section for the full breakdown.</sub></p>

<details>
<summary><b>Lighting and global illumination</b> &nbsp;·&nbsp; <sub>Aether, ReSTIR PT and Reference Path Tracing</sub></summary>

<br/>

Choose a method in **Render Options → Lighting → Global Illumination**. All three methods require hardware ray tracing. **Off** keeps deferred lighting and leaves reflections and shadows under separate controls.

- **[Aether](docs/rendering.md#global-illumination)** *(standard for games)* places light probes on visible surfaces. Each probe traces 64 rays into the scene. When a ray hits a wall, it can pick up light that bounced onto that wall in earlier frames. This lets diffuse light travel around corners without tracing a long path for every pixel.
- **ReSTIR PT** *(experimental)* traces paths for direct lighting, indirect lighting, reflections and shadows. It reuses samples across pixels and frames at a higher GPU cost than Aether.
- **Reference Path Tracing** traces independent camera paths and progressively averages samples while the scene is still, giving you a lighting reference for the other two modes. An optional NRD preview smooths diffuse lighting while preserving traced reflections and transmission. Switch it off to inspect the raw accumulation.

**See the difference.** Open [`lighting_example.world`](worlds/lighting_example.world) and switch from ReSTIR PT to Aether. Look for the red and green light on the sides of the white blocks in the center. Switch to Reference Path Tracing and hold the camera still to compare the color transfer as the image settles.

**Lighting features**

- **Clustered deferred shading** with a GPU-built logarithmic-Z grid and cone-vs-AABB culling for spots, so many local lights cost near-constant time per pixel
- **IES photometric light profiles** (LM-63): spot lights emit the measured beam of a real fixture, from car headlights with regulation cut-offs to architectural downlights, with correct lumens and candela across direct lighting, volumetric fog and path tracing. A feature usually reserved for the big commercial engines
- **Hardware ray-traced reflections and shadows** with a world-space radiance cache shared by reflections and Aether
- **Subsurface scattering** for skin: a Burley diffusion profile with a per-channel radius softens and reddens the light under the surface, and ray-traced transmission lets it glow through thin parts such as ears
- **Atmospheric scattering** and image-based lighting with bent normals
- **Volumetric clouds** (Nubis-style) baked into the sky panorama, with cumulus and cirrus layers, multi-scatter lighting and aerial perspective
- **Froxel volumetric fog**: one view-aligned volume for height and distance fog, sun shafts and underwater caustic shafts, with temporal reprojection and shadowing
- **FFT ocean** with a Tessendorf spectrum and multi-cascade IFFT in compute, driving a camera-following clipmap with choppy displacement, dynamic normals and crest foam
- **Screen-space shadows** (inspired by Days Gone) and **XeGTAO** ambient occlusion
- **[Virtual shadow maps](docs/rendering.md#virtual-shadow-maps)** for detailed sun shadows on DirectX 12, Vulkan, Metal and WebGPU devices with clip distances. The GPU caches visible shadow pages across eight clipmap levels and redraws them as objects move.
- **Shadow map atlas** with fast filtering and penumbra estimation

</details>

<details>
<summary><b>Rendering architecture</b> &nbsp;·&nbsp; <sub>virtualized geometry, bindless resources, GPU-driven rendering, universal HLSL</sub></summary>

<br/>

Geometry, materials, textures, lights, transforms and bounds live in persistent, globally accessible buffers. No per-draw descriptor updates, no per-draw resource binding, no CPU-side draw loops.

- **Zero-binding draw path**: all per-draw data lives in a single bindless storage buffer, push constants carry only an index
- **Single global vertex and index buffer** for all geometry (inspired by id Tech), with **vertex pulling** that bypasses the Input Assembler and is shared by rasterization and ray tracing
- **GPU-driven visibility buffer**: two-phase Hi-Z occlusion culling (frustum, Hi-Z, backface cones) feeds a single mesh-shader visibility pass writing depth + 32-bit triangle/impostor IDs, followed by 8×8 tile classification and specialized indirect compute material resolve (opaque, alpha-tested, impostor) with analytic derivatives and zero 2×2 quad overshading
- **Virtualized geometry** organizes meshes into a hierarchy of clusters built with meshoptimizer. The renderer streams geometry in pages and selects detail based on how large each region appears on screen. Mesh shaders and vertex pulling are both supported.
- **Bindless everything**: materials, lights, samplers, uber shaders, minimal PSO permutations
- **Universal HLSL** compiled for Vulkan (SPIR-V), DirectX 12, Metal (Metal Shader Converter) and WebGPU (SPIR-V to WGSL through Tint)
- **GPU-side asset processing**: mip generation (FidelityFX SPD) and texture compression (Compressonator) at load time, not baked offline
- **Unified deferred rendering**: opaque and transparent surfaces share the same BSDF and render path
- **Async compute** for SSAO and screen-space shadows, in parallel with shadow rasterization

</details>

<details>
<summary><b>Performance, camera and post-processing</b> &nbsp;·&nbsp; <sub>DLSS 4.5, XeSS and FSR 4 upscaling with matching frame generation, Ray Reconstruction, TAAU, VRS, GT7 tonemapping, HDR10</sub></summary>

<br/>

- **NVIDIA DLSS 4.5** Super Resolution (SDK 310.9.16) and **Intel XeSS** 2.0.2 (SDK 3.0.2)
- **AMD FSR upscaling** (FSR SDK 2.4.0) on Windows with Vulkan and D3D12. Select AMD FSR in Renderer Options (or `r.antialiasing_upsampling 5`). The SDK selects FSR 4.1.2 on supported Radeon GPUs and FSR 3.1 on other supported GPUs. Run dependency setup to fetch the signed DLLs.
- **Frame generation** (`r.frame_generation`) from the selected upscaler's vendor: DLSS (Streamline 2.14.16), XeSS or FSR on D3D12, FSR on Vulkan. It adds one generated frame per rendered frame, with frame-generation-aware fps, latency and frame rate limiting
- **NVIDIA DLSS Ray Reconstruction** (`r.ray_reconstruction`) denoises ray-traced reflections and shadows while DLSS upscales, D3D12 only
- **TAAU**: temporal anti-aliasing with built-in upsampling, Halton jitter and variance-clipped history
- **Variable rate shading** and **dynamic resolution scaling**
- **Foliage impostors** let the virtualized geometry system draw distant trees with textured cards that preserve their silhouettes.
- **Texture streaming** within a fixed memory budget
- **Custom GPU breadcrumbs** for crash tracing and post-mortem debugging
- **Physically based camera** with auto-exposure and physical light units (lux, lumens and kelvin)
- **Tonemappers**: ACES, AgX and Gran Turismo 7 (default), with HDR10 output
- **Post-processing**: bloom, motion blur, depth of field, chromatic aberration, film grain and sharpening (CAS)

</details>

<details>
<summary><b>Vehicle dynamics at 1,000 Hz</b> &nbsp;·&nbsp; <sub>Brush and Pacejka tires, thermal brakes, LSD, aero, force feedback</sub></summary>

<br/>

The [vehicle simulation](docs/physics_and_vehicles.md#simulation-step) shares a fixed 1 ms step with the PhysX scene. Each step updates the powertrain, suspension and tire forces before PhysX advances the car.

| System              | Details                                                                                            |
| ------------------- | -------------------------------------------------------------------------------------------------- |
| **Tires**           | Brush or Pacejka MF 5.2, combined slip, temperature, pressure, wear and multiple surfaces |
| **Suspension**      | Convex hull sweep contact, spring-damper, anti-roll bars, bump stops, bump steer, camber and toe   |
| **Weight transfer** | Geometric and elastic lateral split via roll centre heights and roll stiffness                     |
| **Engine**          | Piston and rod inertia, cylinder pressure and friction, with a rigid engine block on four compliant mounts |
| **Drivetrain**      | Turbo, clutch, gearbox, rev matching, open, locked and limited-slip differentials, RWD, FWD and AWD |
| **Brakes**          | Thermal model with fade, front/rear bias and slip-threshold ABS                                    |
| **Aerodynamics**    | Drag, front and rear downforce, ground effect, DRS and rolling resistance                          |
| **Steering**        | Ackermann geometry, high-speed reduction and self-aligning torque                                  |
| **Assists**         | ABS, traction control and handbrake                                                                |
| **Integration**     | One vehicle update per 1 ms PhysX step, independent of rendering frame rate |
| **Input**           | Controllers and steering wheels with haptic feedback                                               |
| **Camera**          | GT7-inspired chase camera with speed-based dynamics                                                |

</details>

<details>
<summary><b>Engine systems</b> &nbsp;·&nbsp; <sub>physics, animation, particles, weather, roads, Luau, audio, video, editor, profiler, VR</sub></summary>

<br/>

| System               | Details                                                                                           |
| -------------------- | ------------------------------------------------------------------------------------------------- |
| **Platforms**        | Windows (**DirectX 12** recommended, plus Vulkan), Linux & other platforms (**Vulkan** recommended) and macOS 26.0+ (**Metal 4**), with prebuilt binaries in every **[release](https://github.com/PanosK92/SpartanEngine/releases)**; WebGPU on Windows through Dawn and in the browser through WebAssembly, see **[WebGPU and the web](docs/webgpu.md)** |
| **Physics**          | PhysX with rigid bodies, character kinematics, vehicle dynamics and two-way cloth                 |
| **Animation**        | Skeletal animation with keyframed clips, crossfade blending, four-bone skinning and two-bone IK with ground-aware foot planting |
| **Particles**        | GPU-driven compute emission and simulation, depth-buffer collision and soft blending              |
| **Weather**          | Rain that soaks exposed surfaces, fills puddles and keeps covered areas dry, feeding tire grip    |
| **Procedural roads** | Catmull-Rom spline roads with extruded profiles, terrain conforming, instanced props and path followers |
| **Scripting**        | [Luau](docs/scripting.md) with optional types, C++ bindings and lifecycle callbacks for entities and worlds |
| **Visual scripting** | Node graphs compile to Luau and use the same engine API as hand-written scripts |
| **Audio**            | 3D positional audio, streaming, reverb and procedural engine synthesis via SDL3                   |
| **[Video](docs/systems.md#video-encoding-and-decoding)** | H.264 video encoding and decoding on Windows. Record and play back MP4s with game audio, microphone narration or both |
| **Cinematics**       | Camera cut sequencer with entity tracking, spline-driven movement and exact cut timing            |
| **Entity system**    | Component-based with transform hierarchies, prefabs and XML serialization                         |
| **Threading**        | Hardware-aware thread pool with parallel loops and nested parallelism detection                   |
| **Editor**           | Hierarchy, asset browser, inspector, script, visual script and shader editors, gizmos, profiler and memory viewer |
| **Profiling**        | Nsight/RGP-style timeline with graphics and async compute lanes, RenderDoc integration and a GPU/CPU memory fragmentation map |
| **Asset import**     | 40+ model formats (Assimp), 30+ image formats (FreeImage), 10+ font formats (FreeType)            |
| **VR (WIP)**         | OpenXR with multiview single-pass stereo on Vulkan and DirectX 12                                 |

</details>

## Quick start

> [!TIP]
> **Just want to try it?** Download a [release](https://github.com/PanosK92/SpartanEngine/releases) and run the executable in the extracted folder. The World Launcher helps install the examples. See [Getting started](docs/getting_started.md#world-assets) for the matching asset package.

#### <img src=".github/images/platforms/windows.svg" height="16" alt=""/>&nbsp; Windows &nbsp;<sub>DirectX 12 recommended</sub>

```powershell
# interactive launcher (press 1 for DirectX 12, 2 for Vulkan, 3 for WebGPU, O to open spartan.slnx)
.\generate_project_files.bat

# or non-interactive (d3d12 is recommended on Windows; use vulkan or webgpu for the other backends)
.\generate_project_files.bat vs2026 d3d12
```

#### <img src=".github/images/platforms/linux.svg" height="16" alt=""/>&nbsp; Linux &nbsp;<sub>Vulkan recommended</sub>

```bash
tools/linux_dependencies.sh && ./generate_project_files.sh gmake vulkan && make config=release_x64
```

#### <img src=".github/images/platforms/apple.svg" height="16" alt=""/>&nbsp; macOS 26.0+ &nbsp;<sub>Apple silicon, Metal 4</sub>

```bash
# needs Xcode 26, Homebrew (brew install cmake ninja) and the Metal Shader Converter
# from developer.apple.com/metal/shader-converter, then open spartan.xcworkspace
tools/macos_dependencies.sh && ./generate_project_files.sh xcode4 metal
```

#### <img src=".github/images/platforms/web.svg" height="16" alt=""/>&nbsp; Web &nbsp;<sub>WebGPU</sub>

To just try it: download `spartan_web_webgpu_*.zip` from the releases, unzip, run `python serve.py` and open the printed address in Chrome, Edge or Brave. To build it ([full guide](docs/webgpu.md)):

```powershell
# the browser can't compile hlsl: build the windows webgpu backend and bake the WGSL shader cache once
# (setup downloads Dawn; or press [3] in generate_project_files.bat)
.\generate_project_files.bat vs2026 webgpu
msbuild spartan.vcxproj /p:Configuration=development /p:Platform=x64 /m
.\spartan_webgpu_development.exe --bake-shaders
# needs emsdk (EMSDK or ~/emsdk), cmake, ninja and git, then open http://localhost:8080/spartan.html in a WebGPU browser
python tools/web_build.py deps
python tools/web_build.py engine --world pbr_materials_example.world
python tools/web_build.py serve
```

<details>
<summary><b>Build targets and architecture notes</b></summary>

The executable sits at the project root beside `worlds/`, `scripts/`, `models/` and `data/`. The main `game.world` uses those folders directly. Other worlds keep private assets in `resources/<name>/`. The editor uses `build/` for compiler output, `cache/` for generated files, `settings/` for preferences and `logs/` for diagnostics.

Use **Build Game** to export a standalone folder with the executable, `game.xml`, the selected worlds and their assets. Windows exports include only runtime DLLs from `third_party/` and `third_party/d3d12/`. The [project layout](docs/getting_started.md#project-layout) explains what belongs where.


<br/>

Project generation creates one target, `spartan`, built for the selected graphics backend in three configurations:

| Configuration     | What it is                                       | Executable                          |
| ----------------- | ------------------------------------------------ | ----------------------------------- |
| **`development`** | Optimized with full symbols, the default         | `spartan_<backend>_development.exe` |
| **`debug`**       | Unoptimized                                      | `spartan_<backend>_debug.exe`       |
| **`release`**     | Optimized with link-time optimization            | `spartan_<backend>.exe`             |

The same executable is the editor and the game: `-game` hides the editor panels, and a `game.xml` written by **Build Game** next to the executable turns it into a packaged game that plays its start world directly. The full list of command-line arguments is in [Getting started](docs/getting_started.md#command-line-arguments).

With dependencies already installed, regenerate without downloading them:

```powershell
tools/premake5.exe --file=tools/premake.lua --skip-setup vs2026 d3d12
```

```bash
# macOS
tools/premake5 --file=tools/premake.lua --skip-setup xcode4 metal
```

**Scripting.** Spartan builds the [Luau compiler and VM](third_party/luau/version.txt) from source. Existing `.lua` files and new `.luau` files use the same runtime. See [porting existing scripts](docs/scripting.md#porting-existing-scripts) for language and library differences.

**Engine and world boundary.** There is no game layer in C++. `source/world/world_systems.cpp` installs the world lifecycle hooks for camera controls, vehicle render submissions, breakable trees and the optional world systems (ambient wildlife, ambient atmosphere, road details, layered road surfaces). Vehicle physics and state live under `source/car`, vehicle MCP commands in `source/mcp/mcp_commands_car.cpp`, and traffic, race drivers, route drivers, car resets and skid marks are regular components in `source/world/components`. The [world companion script](docs/scripting.md#world-companion-scripts) enables optional systems through the `WorldSystems` table before the engine builds roads. Worker model imports publish their entity hierarchy through `World::EntityBatch::Commit()` after construction succeeds.

**Physics.** Scene stepping and contact observation use game-independent callbacks. The game installs vehicle contact handling. Vehicle state is opaque to engine consumers. Scripts control vehicles through the [`Physics` component](docs/physics_and_vehicles.md).

**Asset ownership.** World saves record native asset ownership in `OwnedResources`. Automatic cleanup only removes unreferenced files recorded there; unlisted files, shared libraries, sculpt data and generated caches keep their separate lifetimes. Legacy worlds acquire ownership of referenced assets when saved and do not prune unrelated legacy files.

**Component attributes.** Attributes exposed for editing go through the component's setters. Raw copy-only or derived fields are read-only; use the named authoring properties for edits.

**Play lifecycle.** Play startup captures all authored transforms before any component starts, with both phases spread across frames. Stopping play drains completed worker batches before restoration and removal. World unload cancels staged work and clears renderer scene references and temporal history while preserving device lookup tables.

</details>

## Documentation

<table>
  <tr>
    <td width="25%" valign="top"><b><a href="docs/getting_started.md">Getting started</a></b><br/><sub>Build, run, command-line flags and the project layout</sub></td>
    <td width="25%" valign="top"><b><a href="docs/architecture.md">Architecture</a></b><br/><sub>The engine loop, subsystems, threading, events and profiling</sub></td>
    <td width="25%" valign="top"><b><a href="docs/world.md">Worlds and entities</a></b><br/><sub>Components, the <code>.world</code> format, prefabs and resources</sub></td>
    <td width="25%" valign="top"><b><a href="docs/scripting.md">Luau scripting</a></b><br/><sub>Script lifecycle, companion scripts, the full API and <a href="docs/visual_scripting.md">visual scripting</a></sub></td>
  </tr>
  <tr>
    <td valign="top"><b><a href="docs/rendering.md">Rendering</a></b><br/><sub>Frame pass order, bindless GPU-driven design, RHI, shaders, materials</sub></td>
    <td valign="top"><b><a href="docs/physics_and_vehicles.md">Physics and vehicles</a></b><br/><sub>PhysX, cloth, the 1,000 Hz car model, <code>.car</code> files, AI, input</sub></td>
    <td valign="top"><b><a href="docs/systems.md">Engine systems</a></b><br/><sub>Animation, audio, video, navigation, networking, terrain, weather, cinematics, XR, Steam</sub></td>
    <td valign="top"><b><a href="docs/console_variables.md">Console variables</a></b><br/><sub>The cvar system and every registered cvar</sub></td>
  </tr>
  <tr>
    <td valign="top"><b><a href="docs/editor.md">Editor</a></b><br/><sub>Panels, shortcuts, undo and the game builder</sub></td>
    <td valign="top"><b><a href="docs/mcp.md">MCP bridge</a></b><br/><sub>Driving the live engine from AI agents and tools</sub></td>
    <td valign="top"><b><a href="docs/testing_and_ci.md">Testing and CI</a></b><br/><sub>Smoke tests and the build pipeline</sub></td>
    <td valign="top"><b><a href="docs/code_style.md">Code style</a></b><br/><sub>Conventions for contributions</sub></td>
  </tr>
  <tr>
    <td valign="top"><b><a href="docs/webgpu.md">WebGPU and the web</a></b><br/><sub>The fourth RHI, native through Dawn and in the browser through WebAssembly</sub></td>
  </tr>
</table>

## In the wild

<table>
  <tr>
    <td width="25%" valign="top"><b>Godot Engine</b><br/><sub>Integrates Spartan's TAA</sub><br/><sub><a href="https://github.com/godotengine/godot/blob/37d51d2cb7f6e47bef8329887e9e1740a914dc4e/servers/rendering/renderer_rd/shaders/effects/taa_resolve.glsl#L2">Source →</a></sub></td>
    <td width="25%" valign="top"><b>S.T.A.L.K.E.R. Anomaly</b><br/><sub>Ships a rendering addon built on Spartan's source</sub><br/><sub><a href="https://www.moddb.com/mods/stalker-anomaly/addons/screen-space-shaders">ModDB →</a></sub></td>
    <td width="25%" valign="top"><b>Published book</b><br/><sub>Jesse Guerrero's beginner programming book features Spartan's code and community</sub><br/><sub><a href="https://www.amazon.com/dp/B0CXG1CMNK">Amazon →</a></sub></td>
    <td width="25%" valign="top"><b>Origin</b><br/><sub>A portfolio piece at the <a href="https://en.wikipedia.org/wiki/University_of_Thessaly">University of Thessaly</a> under Professor <a href="https://ds.uth.gr/en/staff-en/faculty-en/kokkoras/">Fotis Kokkoras</a></sub></td>
  </tr>
</table>

<p align="center"><sub>Projects built on Spartan code can be featured here. <b><a href="https://x.com/panoskarabelas">Get in touch →</a></b></sub></p>

## Ready for games?

> **Yes.** Older coverage, like *"The BEST Game Engine You SHOULDN'T Use"*, describes an engine that no longer exists. Back then Spartan was a renderer. Today it has the editor, scripting, standalone runtime, packaging and Steam support to ship — and on open-world scale, streaming throughput and real-time rendering it operates in a league well beyond typical open-source engines.
>
> The one thing that hasn't changed is support: if you need hand-holding, pick something else. If you don't, **Spartan is ready.**

## Community

<table>
  <tr>
    <td width="50%" valign="top">
      <b><a href="https://discord.gg/TG5r2BS">Discord</a></b><br/>
      <sub>Rendering deep dives and work in progress, with 600+ engineers.</sub>
      <br/><br/>
      <b><a href="https://github.com/PanosK92/SpartanEngine/wiki/Contributing">Contribute</a></b><br/>
      <sub>Contributors get <a href="https://github.com/PanosK92/SpartanEngine/wiki/Perks-of-a-contributor">exclusive perks</a> designed to accelerate learning.</sub>
      <br/><br/>
      <b><a href="https://github.com/sponsors/PanosK92">Sponsor</a></b><br/>
      <sub>Funds the hosting behind the one-click setup.</sub>
    </td>
    <td width="50%" valign="top">
      <a href="https://youtu.be/OZRwCZhglsQ"><img src=".github/images/podcast.png" alt="Panos Karabelas podcast"/></a><br/>
      <b>Podcast</b> &nbsp;·&nbsp; <sub><i>Exploring the tech world and beyond</i>, conversations across cutting-edge industries, on <a href="https://youtu.be/OZRwCZhglsQ">YouTube</a> and <a href="https://open.spotify.com/show/5F27nWKn9TZdClc5db9efY">Spotify</a></sub>
    </td>
  </tr>
</table>

## License

> [!NOTE]
> Released under the **[Spartan Engine License 2.0](license.md)**. **Free for noncommercial use, and free for commercial use until a product earns $1M**, for any team under $25M a year. No sign-up, no approval.

| Who | What you pay |
| --- | --- |
| Hobbyists, students, noncommercial projects | Nothing |
| Organizations under $25M a year (revenue plus funding) | Nothing until a product earns $1M, then 3% of revenue above $1M |
| Organizations at $25M a year or more | Custom agreement, [get in touch](https://panoskarabelas.com/) |
| Selling Spartan itself as an engine, SDK, or hosted service | Custom agreement, [get in touch](https://panoskarabelas.com/) |

<details>
<summary>License summary</summary>

<br/>

Use, modify, and redistribute the engine, including reusing its code in other projects. Keep the copyright notice identifying **Panos Karabelas** and the license with redistributed code; compiled distributions must carry them in documentation or accessible legal notices. No splash screen or logo is required.

Each product keeps the terms of the license version it first shipped under, for its lifetime. One-time buyouts are available on request. Third-party components retain their own licenses, and copies previously released under MIT retain their existing permissions.

See [license.md](license.md) for the complete terms and the [license FAQ](license_faq.md) for plain-language answers.

</details>

<br/>

<p align="center"><sub>Built by <a href="https://panoskarabelas.com/">Panos Karabelas</a> &nbsp;·&nbsp; 12 years and counting</sub></p>
