# Getting started

> **Just want to try Spartan?** Prebuilt binaries for Windows (DirectX 12, Vulkan, WebGPU), Linux, macOS and Web ship with every [GitHub release](https://github.com/PanosK92/SpartanEngine/releases). Open the **World Launcher** to install the [example worlds and assets](#world-assets). You can also try the [live WebGPU browser demo](https://panoskarabelas.com/engine/live/) with nothing installed.

---

## Supported platforms and backends

| Platform | Toolchain | CPU / GPU | Graphics backend | Output |
| -------- | --------- | --------- | ---------------- | ------ |
| **Windows 10/11 (x64)** | Visual Studio 2026 (`vs2022` also generates) | AVX2 CPU; D3D12 or Vulkan 1.3 GPU | **DirectX 12** *(recommended on Windows)*, **Vulkan**, **WebGPU** (Dawn) | `spartan.slnx` |
| **Linux (x64)** | GCC or Clang + `make` | AVX2 / FMA / F16C CPU; Vulkan 1.3 GPU | **Vulkan** *(recommended on Linux & non-Windows)* | `Makefile` |
| **macOS 26.0+ (Apple silicon)** | Xcode 26, Homebrew `cmake` & `ninja`, [Metal Shader Converter](https://developer.apple.com/metal/shader-converter/) | Apple silicon | **Metal 4** *(recommended on macOS)* | `spartan.xcworkspace` |
| **Web (Browser)** | [Emscripten](https://emscripten.org/) (`emsdk`), CMake, Ninja, Python 3 | Chrome, Edge or Brave with WebGPU | **WebGPU** (WebAssembly), see [WebGPU and the web](webgpu.md) | `web/spartan.html` |

Hardware ray tracing is optional. Supported GPUs can run [Aether, ReSTIR PT and Reference Path Tracing](rendering.md#global-illumination), as well as ray-traced shadows and reflections. Choose a GI method under **Render Options → Lighting → Global Illumination**.

---

## Project generator

Project files are generated with [Premake](https://premake.github.io/) via [`tools/premake.lua`](../tools/premake.lua) and [`tools/setup.lua`](../tools/setup.lua). Run the launcher script for your platform with **no arguments** for the interactive menu, or pass `<action> <api>` directly for scripts and CI.

If you already had a checkout before the switch to Luau, regenerate your project files once before rebuilding. Spartan compiles the [bundled Luau sources](../third_party/luau) directly. No separate scripting SDK is required.

### Interactive launcher

Double-click **`generate_project_files.bat`** (Windows) or run **`./generate_project_files.sh`** (Linux / macOS).

- **Workspace status**: shows the currently generated backend and whether the prebuilt library archive is cached locally.
- **Single-keypress selection**: press a key directly (no Enter required):
  - **`[1]`** — Visual Studio 2026 · **DirectX 12** *(recommended on Windows; includes D3D12 Agility SDK)*
  - **`[2]`** — Visual Studio 2026 · **Vulkan**
  - **`[3]`** — Visual Studio 2026 · **WebGPU** *(Windows, via Google Dawn)* or **GNU Make · Vulkan** *(recommended on Linux & non-Windows)*
  - **`[4]`** — **Xcode · Metal** *(recommended on macOS, in `generate_project_files.sh`)*
  - **`[S]`** — **Sync dependencies only** *(download, verify & stage SDKs without regenerating project files)*
  - **`[F]`** — **Fast regenerate** *(toggles `--skip-setup` to skip dependency checks when SDKs are already staged)*
  - **`[0]`** — Exit
- **Live pipeline feedback**: step-by-step progress bars for downloads (with size, throughput and ETA), SHA-256 verification, 7-Zip extraction and runtime DLL staging.
- **One-key open** *(Windows)*: once generation finishes, press **`[O]`** to open `spartan.slnx` in Visual Studio, **`[R]`** to return to the menu, or **`[Q]`** to exit.

### Non-interactive CLI (scripts and CI)

Pass the Premake action and optionally the graphics backend directly (omitting the backend defaults to `d3d12` on Visual Studio, `vulkan` on GNU Make, and `metal` on Xcode). CI environments (`CI`, `GITHUB_ACTIONS`, `NO_COLOR`, or `SPARTAN_PLAIN=1`) automatically switch to clean plain-text output without escape codes.

```powershell
# Windows: full setup + project generation (d3d12 is default; pass vulkan or webgpu for other backends)
.\generate_project_files.bat vs2026 d3d12

# Windows: fast regenerate without re-running dependency setup
.\generate_project_files.bat vs2026 d3d12 --skip-setup
```

---

## Build by platform

### Windows

1. **Generate the solution** (interactive menu, or pick a backend directly):

   ```powershell
   # interactive launcher (press 1 for DirectX 12, 2 for Vulkan, 3 for WebGPU)
   .\generate_project_files.bat

   # or non-interactive (d3d12 is default; pass vulkan or webgpu for other backends)
   .\generate_project_files.bat vs2026 d3d12
   ```

2. **Build and run**:
   - Press **`[O]`** in the launcher (or open `spartan.slnx` in Visual Studio 2026), choose **`development`** *(default)*, and build.
   - Or build from the command line with MSBuild:

   ```powershell
   msbuild spartan.vcxproj /p:Configuration=development /p:Platform=x64 /m
   ```

3. Run `.\spartan_d3d12_development.exe` from the repository root.

### Linux

Install the system/third-party dependencies once, generate the Makefile, and build:

```bash
tools/linux_dependencies.sh
./generate_project_files.sh gmake vulkan
make config=development_x64 -j$(nproc)   # or config=release_x64
```

### macOS

Requires **macOS 26.0+** on Apple silicon, **Xcode 26**, Homebrew (`brew install cmake ninja`), and Apple's [Metal Shader Converter](https://developer.apple.com/metal/shader-converter/).

```bash
tools/macos_dependencies.sh
./generate_project_files.sh xcode4 metal
```

Open `spartan.xcworkspace` in Xcode and build.

### Web (WebGPU / WebAssembly)

**Quick try (prebuilt):** download `spartan_web_webgpu_*.zip` from [releases](https://github.com/PanosK92/SpartanEngine/releases), unzip, run `python serve.py`, and open the printed URL in Chrome, Edge or Brave.

**Build from source:** browsers cannot run DXC at runtime, so shaders are compiled to WGSL once by the native Windows WebGPU build and cached for the browser package.

1. **Generate and build the native Windows WebGPU backend** (setup automatically downloads and links Google Dawn):

   ```powershell
   .\generate_project_files.bat vs2026 webgpu   # or press [3] in the interactive menu
   msbuild spartan.vcxproj /p:Configuration=development /p:Platform=x64 /m
   ```

2. **Populate the WGSL shader cache** (runs headless and exits as soon as all shaders finish compiling; add `--software-gpu` if no GPU is present):

   ```powershell
   .\spartan_webgpu_development.exe --bake-shaders
   ```

3. **Build the WebAssembly dependencies, package a world, and serve locally** (requires `emsdk`, CMake, Ninja, Git and Python 3):

   ```powershell
   python tools/web_build.py deps                                        # once: wasm32 PhysX, Assimp, FreeImage, Luau, meshoptimizer
   python tools/web_build.py engine --world pbr_materials_example.world  # outputs web/spartan.html, .js, .wasm, .data
   python tools/web_build.py serve                                       # serves http://localhost:8080/spartan.html
   ```

See [WebGPU and the web](webgpu.md) for architecture details, caching rules and limitations.

---

## Generator reference

### Actions, backends and options

| Argument | Values | Notes |
| -------- | ------ | ----- |
| **Action** | `vs2026`, `vs2022`, `gmake`, `gmake2`, `codelite`, `xcode4`, `setup` | `setup` syncs dependencies and runtime files without generating project files |
| **Graphics API** | `d3d12`, `vulkan`, `metal`, `webgpu` | Defines `API_GRAPHICS_<API>` and selects the matching RHI backend and vendor SDKs (defaults to `d3d12` on Visual Studio, `vulkan` on GNU Make, `metal` on Xcode) |
| `--skip-setup` | *(flag)* | Regenerates project files using already staged dependencies (`[F]` in the launcher) |
| `--build-tag=<name>` | letters, digits, `_` | Generates an isolated project under `build/<name>/` with a separate exe name so a running editor binary stays unlocked |

### Build configurations

Generation creates one project, `spartan`, with three configurations:

| Configuration | Purpose | Optimization & symbols | Example Windows executable |
| ------------- | ------- | ---------------------- | -------------------------- |
| **`development`** | Default daily driver | Optimized, full PDB symbols, incremental link, no LTO | `spartan_d3d12_development.exe` |
| **`debug`** | Stepping & diagnostics | Unoptimized, debug CRT | `spartan_d3d12_debug.exe` |
| **`release`** | Shipping / benchmarks | Optimized with LTO, symbols kept for crash dumps | `spartan_d3d12.exe` |

Every configuration writes its executable to the repository root. Object files and Windows symbols go under `build/obj/<api>/`, separated by platform and configuration. For example, `.\generate_project_files.bat vs2026 d3d12 --build-tag=test` puts the solution and intermediates in `build/test/` and produces `spartan_d3d12_test_development.exe` at the root when built in development mode.

### What setup does

[`tools/setup.lua`](../tools/setup.lua) runs automatically during generation (unless `--skip-setup` is passed). On Windows it executes a verified, cached pipeline:

1. Download `libraries.7z` into `third_party/libraries/` and verify its SHA-256 checksum, reusing the cached archive if it matches.
2. Extract the libraries required by the selected backend.
3. For Vulkan and DirectX 12, prepare the Intel XeSS, NVIDIA DLSS and AMD FidelityFX runtimes, including frame generation and Ray Reconstruction.
4. For DirectX 12 and WebGPU, prepare the DirectX 12 Agility SDK.
5. Prepare the optional Steamworks SDK.
6. For WebGPU, link `webgpu_dawn.dll` and stage `tint.exe`.
7. Stage the required DLLs in `third_party/` and Agility components in `third_party/d3d12/`. If Steamworks is available, write `steam_appid.txt` beside the executable for local development.

On Linux and macOS, `tools/linux_dependencies.sh` and `tools/macos_dependencies.sh` build dependencies. Setup places runtime libraries beside the executable. All desktop targets read `data/` directly, so editing a shader, font or engine texture requires no setup step.

### World assets

The repository tracks `worlds/*.world`. Example assets are distributed separately as `project.7z`. Place the matching archive beside the editor and install it in the **World Launcher**. The launcher verifies the archive against `data/project_package.xml` using SHA-256. When the local archive is absent, the launcher downloads it from the URL in the manifest. Missing world files come from GitHub.

The seven folders at the root of a layout 2 archive are `audio/`, `models/`, `previews/`, `resources/`, `scripts/`, `surfaces/` and `timelines/`. See [World authoring](../worlds/readme.md) for asset conventions.

---

## Run

By default, the executable's directory is the project root. To edit another game, run `.\spartan_d3d12_development.exe --project-root=..\game --world worlds/game.world`. The editor reads assets and writes settings relative to that project's root. The engine still supplies `data/` from beside its executable.

- Launch the executable and choose a world in the **World Launcher**, or press **Ctrl+O**.
- Press **F5** to play, **F6** to pause, and **Ctrl+P** to search every shortcut.

### Command-line arguments

| Argument | Effect |
| -------- | ------ |
| `--world <file>` | Opens a world at startup. Relative paths start at the project root. |
| `--project-root=<directory>` | Opens a project containing `worlds/`. Relative project paths are resolved from the directory where the command was run. |
| `-game` | Hides the editor. With `--project-root` and `--world`, starts the project directly in Play mode using player settings. |
| `--headless`, `-headless` | Hidden window, no editor UI, no Steam, does not overwrite `spartan.xml`, logs to `logs/log_headless.txt` |
| `--headless-size=2560x1440` | Sets the hidden window size for captures. Accepts widths of 320–8192 and heights of 180–8192. Requires `--headless`. |
| `--trace-streaming` | Logs changes to the camera's selection of detailed instances, including the placement file, active count and first root index. |
| `--mcp-control` | Starts the [MCP bridge](mcp.md) on `127.0.0.1` |
| `--mcp-port=<n>` | Sets the MCP bridge port (default `47777`) |
| `--mcp-hidden` | Combined with `--mcp-control`, runs headless |
| `--no-steam` | Skips Steamworks initialization |
| `--mega-geometry` | D3D12 on supported NVIDIA GPUs. Enables clustered ray tracing for static meshes marked `RenderFlags::ClusteredRayTracing`. Other meshes keep conventional acceleration structures. Without the switch or driver support, marked meshes still trace their finest detail using standard DXR. |
| `--bake-shaders` | Compiles all renderer shaders headless and exits without rendering a frame (populates shader caches, including WebGPU WGSL) |
| `--software-gpu` | WebGPU only: forces Dawn onto Windows WARP software rasterization |
| `--ci-smoke-test` | CPU-only startup test: no window or GPU, ten idle ticks, then exit (see [Testing and CI](testing_and_ci.md)) |
| `-ci_test` | Runs the GPU smoke-test suite after the first frame |
| `--ci-exit` | Closes the window once `-ci_test` finishes |

Example (driving a live instance through the MCP bridge):

```powershell
.\spartan_d3d12_development.exe --mcp-control --mcp-port=47777 --no-steam
```

To open the bundled physics scene at startup, append `--world worlds/physics_example.world`. You can also load worlds through the UI or the MCP `world_load` tool.

### Shipping a game

A packaged game is the same executable placed next to a `game.xml` manifest ([`source/core/game_manifest.h`](../source/core/game_manifest.h)). When `game.xml` is present, the editor and MCP bridge are disabled and the start world loads and plays directly. Open **Build Game** (**Ctrl+Shift+B**) in the editor to produce a distributable package; see [Editor](editor.md#game-builder).

---

## Project layout

A game opens from its root. For `worlds/game.world`, use `scripts/game.lua` or `scripts/game.luau` as the [companion script](scripting.md#world-companion-scripts). Assets such as `meshes/`, `materials/`, `textures/` and `cars/` live beside `scripts/`. Additional worlds keep private assets in `resources/<name>/`.

| Path | Contents |
| ---- | -------- |
| Project root | Executable, `game.xml` for a packaged game, `tint.exe` for WebGPU and optional `steam_appid.txt` |
| `worlds/` | World definitions |
| `models/`, `scripts/`, `audio/`, `surfaces/` | Models, Luau scripts, sounds and shared surface textures |
| `resources/<name>/` | Private assets and scripts for an additional world |
| `previews/`, `timelines/` | World thumbnails and named sequences |
| `data/` | Engine shaders, fonts, icons and textures |
| `third_party/` | Windows runtime DLLs, including Agility under `d3d12/`. In a source checkout this also holds development SDKs, which stay out of exports. |
| `settings/` | Preferences, editor layout and game build options |
| `logs/`, `crashes/` | Session logs and crash dumps |
| `cache/` | Pipeline and shader caches, plus per-world bakes under `generated/<name>/` |
| `build/` | Compiler intermediates, symbols and tagged projects |
| `web/` | Browser build output |

---

## Next steps

- [Architecture](architecture.md) — how the engine loop, threading, events and frame graph fit together.
- [Rendering](rendering.md) — frame pass order, bindless GPU-driven rendering, RHI backends and shaders.
- [WebGPU and the web](webgpu.md) — native Dawn builds, WGSL caching and Emscripten browser packaging.
- [Worlds, entities and components](world.md) — authoring scenes, prefabs and assets.
- [Luau scripting](scripting.md) and [Visual scripting](visual_scripting.md) — writing gameplay.
