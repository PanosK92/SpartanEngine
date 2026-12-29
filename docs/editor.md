# Editor

The editor is the same executable as the game. It is an ImGui interface over the live engine ([`source/editor`](../source/editor)); pressing play simulates the world in place, and stopping restores it exactly.

## Projects

Choose **New Project** on the desktop startup screen or under **File**. Enter a name and choose the parent folder. Check the path below **Location** before selecting **Create & Open**. Spartan creates a new folder and leaves existing folders untouched.

**Default** starts with a camera, sunlight and solid ground. **Blank** starts with only a camera. Both work offline and save the starting scene in `worlds/game.world`. The project opens in a separate editor window.

To return to a project, choose **Open Project** and select the folder containing `worlds/`. To try examples without creating a project, choose **Browse All Worlds**.

## Panels

All panels dock and are listed under **View**. They are registered in [`editor_widgets.cpp`](../source/editor/editor_widgets.cpp).

| Panel | Purpose |
| ----- | ------- |
| **Viewport** | The scene, with picking and the transform gizmo |
| **World** | Entity hierarchy: drag to reparent, right-click to create |
| **Properties** | Inspector for the selected entity's transform and components |
| **Environment** | Time of day, date, location, clouds, rain, wind, puddles, mist, grass dryness |
| **Assets** | Asset browser. Right-click for new folders, Luau scripts and materials; **Import Model** brings in meshes |
| **Console** | Log output and the cvar prompt |
| **Renderer Options** | Renderer features, quality settings and debug views, one page per category. The search covers every page |
| **Profiler** | CPU, graphics and async compute timelines |
| **Memory** | CPU and GPU allocations and fragmentation |
| **Resource Viewer** | Everything in the resource cache |
| **Project Health** | [Trace references, find missing files and clean up unused assets](#project-health) |
| **Texture Viewer** | Render targets and textures, per mip |
| **Shader Editor** | Edit and hot-reload HLSL |
| **Script Editor** | Edit and reload [Luau scripts](scripting.md) in `.lua` or `.luau` files |
| **Visual Script** | Node graph editor for [visual scripts](visual_scripting.md); open it with **Edit graph** on a Script component |
| **Terrain** | Create terrain, sculpt with brush tips, paint material layers and place vegetation (see [Terrain](terrain.md)) |
| **Sequencer** | [Drive replays](#drive-replays) and [cinematic timelines](systems.md#cinematics) |
| **Video Recorder** | [Record a walkthrough and review clips](#video-recorder) on Windows |
| **Mesh Doctor** | [Find meshes with more triangles than their size needs and make them lighter](#mesh-doctor) |
| **Tree Creator** | Procedural tree species |
| **Build Game** | The game builder |
| **Spartan AI** | In-editor assistant over the [MCP bridge](mcp.md) |
| **Documentation** | These docs inside the editor (**F1** or **Help > Documentation**): search, links between pages, back and forward |

The **Documentation** panel reads the markdown in the repository's `docs/` folder, starting at `docs/readme.md` and following its links, plus the root `readme.md`. The sidebar lists the pages and the open page's sections. The search box (**Ctrl+F**) matches every word typed across all pages, lists each paragraph it finds and highlights the words on the page. Links to other markdown files open in the panel, `#anchor` links scroll to the heading, web links open in the browser, and links to source files open them with the system's default program. **Alt+Left** / **Alt+Right** or the mouse side buttons go back and forward, **Reload** picks up edits to the files, and code blocks have a **Copy** button. If local documentation is missing, the panel downloads the docs from GitHub in the background into `cache/docs/`, keeping the repository layout so links work the same. The saved copy opens instantly next time and is refreshed once per session (or with **Reload**). Pages linked from outside `docs/` download when opened, and links to source files open on GitHub.

The **World Launcher** lists every `.world` in `worlds/`. Double-click a card or press Enter to open a world. Use F2 to rename it, Del to delete it and right-click for more actions. **Documentation (F1)** opens these pages inside the engine. For a new installation, the launcher installs [example assets](getting_started.md#world-assets) from a matching `project.7z` and fetches missing world files from GitHub.

## Mesh Doctor

Opening it scans every `.mesh`, `.gltf` and `.glb` of the project in the background. **Density** compares the triangle count with the size of the object: 1x is what the size needs, 10x is ten times more. **Can go** is not an estimate, every mesh is made lighter in memory and the result is measured. Results are remembered, so later scans only read new and changed files.

Select a mesh to see the original next to the light version. **Wireframe** shows the triangles, **Shape change** colors the surface by how far it moved, **UV grid** shows whether textures would slide. Drag to orbit, drag with the right button to pan, use the wheel to zoom and double-click to reset.

**Optimize** writes the light version over the file, in the same format and with the same materials, parts and names. No point of the surface moves further than the limit shown in the panel. Every loose piece in a file gets a limit for its own size, so a bolt on a car or a lamp on a runway keeps its shape, and only the places that would go too far stay as they are. Paint, chrome and glass show the smallest dent in a reflection, so they get a much tighter shading limit and never go past the normal strength. The original is kept in `cache/mesh_doctor/originals/` and **Restore original** brings it back. Optimizing twice starts from the original, so errors never add up. Files that cannot be treated safely are **Locked** and say why.

The **Textures** tab lists images larger than 4k and exact copies. It does not change them.

There are no LODs involved: full detail is streamed by the virtual geometry, this makes that full detail smaller.

## Project Health

Loading a world logs missing paths and stale ownership records in the Console. Open **View > Widgets > Project Health** for a background scan of all saved worlds and project assets. Save edits first and use **Scan again** after changes.

Click **Fix project** to apply the listed fixes. The tool restores native files when exactly one recovery copy matches the original project path. It can also reconnect glTF images to unambiguous files beside the model. Remaining problems are grouped by source. Open **Browse references** to follow **Used by**, **Dependencies** or **Owners**.

| Filter | What to do |
| ------ | ---------- |
| **Missing** | Restore any remaining originals or correct their paths. The tool preserves unresolved references. |
| **Stale ownership** | Only a world ownership record remains for a missing file. Cleanup can remove that record. |
| **Unreferenced** | The scan found no path from a retained file. Review files without a known owner manually. |
| **Protected** | Includes loaded resources, source files and assets the engine may find by convention. |
| **Eligible** | Review everything the cleanup button will affect, including unused world-owned files and recognized caches from removed worlds. |

**Fix project** rechecks the plan, moves eligible unused files to a timestamped folder under `project_recovery/`, backs up changed documents and worlds, trims stale ownership lists and scans again. Search and filters only change what you see. The recovery folder mirrors the project root. To undo a cleanup, close the editor and copy individual files back to the same relative paths. Check for newer edits before replacing a file.

The scan follows saved paths, material and model dependencies, known engine conventions, and paths in scripts and available engine sources. Scripts can construct paths at runtime that a static scan cannot predict. Active worlds' generated caches are excluded from the indexed size and cleanup.

## Drive replays

1. Enter Play, get in a car and press **F4** to record. Press **F4** again to stop. Recording and review are both manual.
2. Open **View > Widgets > Sequencer** and choose **Replay > Review drive**. Live physics pauses. Press **Space** with the timeline focused to play or pause. Drag across the drive track to scrub, or click a splash or impact marker. Adjust **Source in** and **Speed** in the Replay menu.
3. Choose **Recorded**, **Chase** or **Free** in the camera list. In Free, hold the right mouse button over the viewport. Use the mouse to look, **WASD** to move, **Q/E** for height, **Shift** for speed and the wheel for zoom.
4. Add a **Fixed shot** from this view, **Track car** to pan from a fixed point, or **Follow car** to move with the vehicle. **Timeline** plays the cuts and uses the original view before the first cut. The world tracks can override recorded lighting and weather.
5. Use **Render** for a silent PNG sequence at the selected frame rate, or **F9** for real-time video with game audio on Windows. **Return to driving** restores the live scene.

**Save drive** before recording or loading another drive, or closing the editor. Takes and their camera edits live in the project's local `recordings/drives/` folder. Use **Load drive**, then review in the same world and car model. Camera edits to a saved take update its companion XML file.

The recorder samples the player, driver, wheel effects, engine and tire sound controls, and cars and dynamic props within 200 m. A hit replays the captured motion of both vehicles. Missing scene objects are reported and skipped. Particle emission is reconstructed, so individual drops can differ. Recording stops at 36,000 samples or when an actor or memory limit is reached.

## Video Recorder

Open the camera button beside **Screenshot** or choose **View > Widgets > Video Recorder**. On Windows, both DirectX 12 and Vulkan record the viewport. The clip shows the 3D view with the game's UI over it: HUD, menus, maps and in-game panels, whether the editor is visible or hidden. Editor panels and the recording timer stay out of the clip.

### Record a walkthrough

1. **Game audio**, **Microphone** and **Mouse cursor** start checked each session. Uncheck **Mouse cursor** to leave the pointer out of the video. The default microphone opens when recording starts. Check **Desktop audio** to add what other apps are playing, such as music or a voice call. It leaves out the game itself, so it can be combined with **Game audio**. Use the gear to adjust each recording level independently or turn off automatic transcription. These settings leave live game volume unchanged.
2. Press **F9** to start, even with the panel closed. Check the mic meter in the panel as you speak. **F10** pauses and resumes recording without leaving a gap in the clip.
3. Press **F8** as you describe each issue. A marker captures the time and, when available, the world and camera pose.
4. Press **F9** again and wait for **Video saved**. The new MP4 has the world name and recording date in its filename. The recorder preserves the viewport aspect ratio, targets 30 fps at up to 1920 × 1080, and converts HDR to SDR. Video uses H.264 and optional audio uses AAC.

### Keep commentary audible

All automatic controls in the gear menu start enabled. Leave the sliders at 100% for a first take.

- **Level microphone automatically** raises quiet words, softens loud speech, filters out low rumble and corrects a boxy or dull microphone. It learns your voice over the first seconds of speech. The Microphone slider applies after leveling, so you can still adjust your voice during a take.
- **Remove breathing** fades breaths between words down to the level of the room, so the background stays steady. A whisper has no pitch and counts as a breath, turn this off to whisper.
- **Lower game and desktop audio while speaking** aims to keep speech about 12 dB above music and effects. It holds through short pauses between words and brings the rest back up smoothly when you stop. **Current reduction** shows the change as you speak. **Maximum reduction** limits how far the other audio can drop, with a default of 24 dB.

The automatic mix also limits sudden peaks before encoding. Turn them all off for a manual mix. Changes affect only new audio in the recording. Each MP4 contains one mixed stereo track.

### Manage recordings

The library lists the newest clips first. The folder button opens `recordings/` in the current project. Older `recording_*.mp4` files in the project root still appear in the library.

- Click a thumbnail to play, or click the flag to review feedback with the clip paused. Drag the timeline or change playback speed from 0.5× to 2×.
- Click the pencil, type a name without the extension and press **Enter** to rename. Renaming an older clip moves it into `recordings/`.
- Click the copy icon and paste into an app that accepts files, or drag a clip directly into the app.
- Click the trash bin for one clip or use **Select** for several. **Undo** cancels the move to the Windows Recycle Bin for eight seconds. If the file is still being transcribed or exported, Spartan finishes the rename or deletion once the file is free. Closing the editor completes pending deletions.

### Review and share

**Feedback** lists editable markers and transcript lines. Click a timestamp to seek. To revisit a recorded camera pose, stop Play, open the same saved world, exit any camera override and click the marker's camera icon. Markers added during playback capture only the timestamp.

Narrated recordings use local Windows speech recognition on the mixed audio. Install a Windows desktop speech recognition language if needed. **Transcript > Transcribe** can process an existing clip or retry a failed transcription. English phrases such as “please fix” and “too bright” suggest tasks. Correct the text and check the lines you want to share. **Copy feedback** copies the markers and checked lines in time order.

Spartan stores feedback beside each clip in `<video>.mp4.notes.xml`. The library keeps it with the video on rename or deletion. Copying or dragging the MP4 shares the video alone.

In **Trim**, seek to each boundary and choose **Set in** and **Set out**. **Save clip** exports a new MP4 with the selected range and adjusts the timestamps of notes in that range. The original stays intact.

Choose **Save PNG** for a still, or open **Draw** and drag arrows or circles on the paused frame first. Save the PNG before changing frames or tools, which clears the drawing.

## Shortcuts

**Ctrl+P** shows the full list in the editor.

| Shortcut | Action |
| -------- | ------ |
| **F1** | Documentation |
| **F5** / **F6** | Play / pause |
| **Ctrl+S** / **Ctrl+Shift+S** | Save world / save as |
| **Ctrl+O** | Load world |
| **Ctrl+Z** / **Ctrl+Shift+Z**, **Ctrl+Y** | Undo / redo |
| **Ctrl+D** | Duplicate the selection (viewport focused) |
| **F** | Focus the camera on the selection |
| **W** / **E** / **R** / **T** | Translate / rotate / scale / universal gizmo |
| **X** | Toggle local and world space |
| **Z** | Cycle the gizmo pivot (median, active, individual) |
| **Ctrl+Shift+B** | Build Game |
| **Alt+Enter** | Fullscreen |
| **F8** | Mark a moment and camera position while recording on Windows |
| **F9** | Start or stop a video recording on Windows |
| **F10** | Pause or resume a video recording on Windows |
| **F12** | Save a gameplay screenshot as one Ultra HDR JPEG (<code>_hdr.jpg</code>) during HDR output or a PNG during SDR output |
| **Ctrl+0** | Toggle VR |
| **Ctrl+F** | Filter in most panels |

### Camera

Hold the right mouse button to look, and move with **WASD**, **Q**/**E** for down/up and **Shift** to go faster. In play mode, a camera on a character controller walks: **Space** jumps, **Ctrl** crouches. The player can stand and bounce on cloth such as the trampoline in `physics_example.world`.

In play mode, the physics toys sit behind **Alt** so a plain click stays free for gameplay. **Alt + left click** grabs a dynamic body or a cloth at the point under the cursor and drags it until the button is released. Holding the right mouse button with **Alt** and left clicking shoots a box. [`physics_example.world`](physics_and_vehicles.md#example-world) is built for trying both, and uses the plain click for its experiment buttons.

## Undo and redo

Every edit is a `Command` with `OnApply` and `OnRevert` pushed onto the [`CommandStack`](../source/commands/command_stack.h) (128 steps). Transform drags, entity deletion, component and material edits, terrain sculpting, material paint strokes and sequencer edits are all undoable. New editor features should record their edits through the scopes in [`editor_history.h`](../source/editor/editor_history.h).

## Game builder

**Build Game** ([`game_build.cpp`](../source/editor/game_build.cpp)) packages one or more worlds into a standalone game:

1. Collects the executable, runtime libraries, `data/` from the installed engine, the selected worlds and the assets they reference. **All project assets** includes each project asset folder, useful when scripts construct paths at runtime. Both modes exclude the engine source and SDKs.
2. Writes `game.xml` with the name, version, start world, window mode and Steam settings.
3. Copies everything to the output folder and optionally zips it.

Build Game always takes the Helios icon, banners and intro from the installed engine, even when a project has an older copy of `data/`. The game executable plays the skippable intro on Windows and falls back to the static banner when video playback is unavailable. The same process displays loading progress until the first world is ready. The installed engine can supply `data/textures/loading.bmp` as the 16:9 background for this loading step after the intro.

The packaged executable sees `game.xml`, disables the editor and the MCP bridge, and plays the start world immediately. Options are kept in `settings/game_build.xml`.

Both asset modes include runtime audio in `assets/audio/` and fonts in `assets/fonts/`, including adjacent license files such as `OFL.txt`. Luau can construct those paths at runtime. Keep source scenes and recordings outside these two directories.

### Windows crash reports

Enter a support mailbox under **Build Game → Crash reports** to offer players an email draft. The address is visible in the shipped `game.xml` as `crash_report_email`. Leave it empty to offer just the local report and copy action. Each project has its own address.

After a native crash, the player can prepare an email with a small crash dump attached. The full memory dump stays on the computer. Graphics failures use the session log. If graphics diagnostics were off, **Turn on extra checks for one session** requests validation, GPU breadcrumbs and file logging for the next interactive launch. The player can repeat the same steps and share the new log if the problem returns. Their saved settings stay unchanged.

The report window shows the recipient and warns that files may contain personal information. Nothing is sent automatically. Windows mail apps that support Simple MAPI can open the draft with the file attached. For other apps, the window gives instructions for adding the file by hand. **Show file in folder** locates it and **Copy report** copies just the text. Keep matching executables and PDBs for each release so you can resolve the offsets under report details.
