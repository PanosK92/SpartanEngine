param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateSet("Production", "ConstantSlide", "TMsimple")][string]$ContactLaw = "Production",
    [switch]$ConstantRolling,
    [switch]$FixedShaftSpeed,
    [switch]$LegacyLaunchClutch
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$build = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName
if (!(Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (!$vs) { throw "Install MSVC with x64 build tools" }
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
}
Push-Location $build
try {
    $options = @("/DSPARTAN_VALIDATION_SHAFT_WORK")
    if ($FixedShaftSpeed) { $options += "/DSPARTAN_VALIDATION_FIXED_SHAFT_SPEED" }
    if ($LegacyLaunchClutch) { $options += "/DSPARTAN_VALIDATION_LEGACY_LAUNCH_CLUTCH" }
    if ($ConstantRolling) { $options += "/DSPARTAN_VALIDATION_CONSTANT_ROLLING" }
    if ($ContactLaw -eq "ConstantSlide") { $options += "/DSPARTAN_VALIDATION_CONTACT=1" }
    if ($ContactLaw -eq "TMsimple") { $options += "/DSPARTAN_VALIDATION_CONTACT=2" }
    & cl.exe /nologo /EHsc /std:c++20 /O2 /arch:AVX2 /Gy /MT /MP /DNOMINMAX /DWIN32_LEAN_AND_MEAN /utf-8 /bigobj @options `
        "/I$PSScriptRoot" "/I$root\source" "/I$root\third_party\physx" "/I$root\third_party\physx\physx" `
        "$PSScriptRoot\car_validation.cpp" "$root\source\car\car_simulation.cpp" `
        "$root\source\car\car_simulation_telemetry.cpp" "$root\source\car\car_presets.cpp" `
        /link /OPT:REF "/LIBPATH:$root\third_party\libraries" assimp.lib PhysX_static_64.lib `
        PhysXExtensions_static_64.lib PhysXCommon_static_64.lib PhysXFoundation_static_64.lib PhysXPvdSDK_static_64.lib ws2_32.lib
    if ($LASTEXITCODE) { throw "Vehicle validation build failed" }
} finally {
    Pop-Location
}
