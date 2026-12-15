# Human example groom and skin

For the default Hair_S_Messy cut, the bake groups fibers longer than 27 mm into small locks using their root, midpoint and near-tip positions. A fixed seed makes the result reproducible. The original attachment points and segment lengths are preserved. The nape tapers according to local root density.

The editor commandlet reads the installed UE 5.9 MetaHuman Character groom library and skin textures. The baker binds the curves to the Human example's existing glTF using its face UVs. The source character project is unnecessary. The generated groom belongs beside the model in the local project resources and depends on that specific head mesh.

When the example's `mh_face.xml` is present, the baker copies three PNGs next to it. Normal slots 1 and 2 hold tiled microstructure and the finer pore pattern. Color slot 3 preserves the face mask's pore, lip and eye channels. The original base normal stays in slot 0. If the material is missing, open the Human example once to generate it before baking. The script expects the standard `binaries/project` hierarchy for texture paths.

For an installed shared preset, `shared_preset.patch` points the example at `project/models/human_male/human_male.gltf`. The preset must include the studio chair and door clips. Weather changes use the original fabric colors and only affect runtime materials. Apply the patch once when installing the shared preset. Keep the standalone example's default model path when using the bake instructions below.

The baker also writes `mh_scalp_density.png` to color slot 1. This optional pigment layer replaces the stepped hair shadow at the forehead and nape using the density of the bound roots. Its UV extent and colors are specific to the Human example head. The original albedo stays untouched. Rebuild the layer alongside the groom when changing hairstyles.

From the Spartan root, with the UE 5.9 editor, its C++ toolchain, the optional MetaHuman grooms, Python, NumPy, SciPy and Pillow installed, run the following in PowerShell. Close the example before replacing its groom.

```powershell
$engine = 'C:\Program Files\Epic Games\UE_5.9\Engine'
$work = Join-Path $env:TEMP ("StrandExport-" + [guid]::NewGuid())
Copy-Item tools/metahuman $work -Recurse
New-Item "$work/Content" -ItemType Directory
$project = "$work/StrandExport.uproject"
& "$engine/Build/BatchFiles/Build.bat" StrandExportEditor Win64 Development "-Project=$project" -WaitMutex -NoHotReloadFromIDE
if ($LASTEXITCODE) { throw 'Editor build failed' }
& "$engine/Binaries/Win64/UnrealEditor-Cmd.exe" $project -run=CurveDump -unattended -nop4 -nullrhi -nosound -nosplash -NoShaderCompile -stdout -FullStdOutLogOutput
if ($LASTEXITCODE) { throw 'Curve export failed' }
python "$work/bake.py" $work binaries/project/human_example_resources/models/metahuman/metahuman.gltf
if ($LASTEXITCODE) { throw 'Groom bake failed' }
```

After checking the output, the scratch project in `$work` can be discarded. Keep the original glTF and its binary buffer. Rebuild the groom if the mesh changes. Without a sidecar Spartan uses the card-based reconstruction.

The local Human example script is outside version control. Apply `git apply tools/metahuman/studio.patch` once on an unmodified lighting setup to reproduce the portrait framing and Rembrandt lights. Use F1 for the studio, F2 and F3 for outdoor lighting, Space for rotation, G for a gust, C to cycle framing and R to reset.

The binary layout is little-endian. The header contains `SPGROOM1` and four uint32 counts for scalp, brows, combined beard and mustache, and lashes. Each scalp record stores six float3 points and a float width in meters. Facial records contain four points, width, three triangle vertices in bind space and three barycentric weights. Guides from Unreal are excluded. Spartan selects simulation guides at load time.
