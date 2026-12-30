# Spartan Engine documentation

Spartan was documented by its code for twelve years. These pages are the map: they explain how the pieces fit, where each one lives and which file to open next. The code remains the source of truth, so every page links to it.

## Start here

| Page | Read it when you want to |
| ---- | ------------------------ |
| [Getting started](getting_started.md) | Build the engine, run it, and learn the command-line flags and the project layout |
| [Architecture](architecture.md) | Understand the engine loop, the subsystems, threading, events, logging and profiling |
| [Worlds, entities and components](world.md) | Build scenes: the entity model, every component, the `.world` format, prefabs and resources |
| [Luau scripting](scripting.md) | Write gameplay with entity and world scripts, use the engine API and [port existing scripts](scripting.md#porting-existing-scripts) |
| [Visual scripting](visual_scripting.md) | Build gameplay as node graphs that compile to Luau, with a tutorial world |

## Systems

| Page | Covers |
| ---- | ------ |
| [Rendering](rendering.md) | Frame pass order, the bindless GPU-driven design, the RHI backends, shaders, lights, cameras and materials |
| [WebGPU and the web](webgpu.md) | The fourth RHI backend: native Windows builds via Dawn, WGSL shader caching and WebAssembly browser builds |
| [Physics and vehicles](physics_and_vehicles.md) | PhysX integration, the physics example world, cloth, real-time 3D Voronoi destruction, the 1,000 Hz vehicle simulation, `.car` definitions, AI drivers and input |
| [Terrain](terrain.md) | Creating and sculpting terrain step by step, ground materials, vegetation scatter and what to check when the tool seems not to work |
| [Roads](roads.md) | Building roads step by step, joining them into junctions, fitting them to the ground, surfaces and traffic |
| [Engine systems](systems.md) | Animation, audio, [video encoding and decoding](systems.md#video-encoding-and-decoding), navigation, networking, procedural geometry, weather, XR and Steam |
| [Console variables](console_variables.md) | The cvar system and every registered cvar, grouped by subsystem |

## Tools and workflow

| Page | Covers |
| ---- | ------ |
| [Editor](editor.md) | Panels, shortcuts, undo/redo, the sequencer and the game builder |
| [MCP bridge](mcp.md) | Driving the live engine from AI agents and scripts, and adding new bridge commands |
| [Testing and CI](testing_and_ci.md) | Smoke tests, the GPU test suite and the GitHub Actions pipeline |
| [Code style](code_style.md) | Naming, formatting and file conventions for contributions |

## Elsewhere in the repository

- [`worlds/readme.md`](../worlds/readme.md): every bundled world and what it shows, where a world's files and assets live, and the rules for keeping them separate.
- [`source/navigation/readme.md`](../source/navigation/readme.md): the streamed navigation mesh.
- [`source/network/readme.md`](../source/network/readme.md): UDP sessions, messages and transform replication.
- [`source/rendering/decals.md`](../source/rendering/decals.md): surface decals, vehicle dirt and paint scratches.
- [`tools/mcp/spartan_engine/readme.md`](../tools/mcp/spartan_engine/readme.md): the Node MCP server in full detail.

## Reading the source

A good order for a first read:

1. [`source/core/main.cpp`](../source/core/main.cpp): process entry, working directory and crash handler.
2. [`source/editor/editor.cpp`](../source/editor/editor.cpp): the main loop.
3. [`source/core/engine.cpp`](../source/core/engine.cpp): subsystem start-up, the per-frame tick and shutdown.
4. [`source/world/world.cpp`](../source/world/world.cpp) and [`source/world/entity.h`](../source/world/entity.h): the scene.
5. [`source/rendering/renderer.cpp`](../source/rendering/renderer.cpp): `Renderer::ProduceFrame()` is the frame from top to bottom.
