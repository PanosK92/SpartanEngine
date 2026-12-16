#requires -Version 5.1
# Build the example assets locally. Publishing is a separate step.
[CmdletBinding()]
param([string]$SevenZip = "$env:ProgramFiles\7-Zip\7z.exe")
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location -LiteralPath $root
try {
    $folders = 'audio','models','previews','resources','scripts','surfaces','timelines'
    foreach ($folder in $folders) {
        $directory = Get-Item -LiteralPath $folder -Force
        if (!$directory.PSIsContainer -or $directory.LinkType -or
            (Get-ChildItem -LiteralPath $folder -Force -Recurse -Attributes ReparsePoint)) {
            throw "Expected a local asset folder without links at $folder."
        }
    }
    foreach ($world in Get-ChildItem -LiteralPath worlds -Filter '*.world' -File) {
        if (!(Test-Path -LiteralPath "resources/$($world.BaseName)" -PathType Container)) {
            throw "Missing example resources for $($world.Name)."
        }
    }

    [void][IO.Directory]::CreateDirectory("$root/build")
    $temp = Join-Path $root "build/project-$([guid]::NewGuid()).7z"
    $exclude = '-xr!generated_cache','-xr!thumbnails','-xr!__pycache__','-xr!*.lock','-xr!*.log',
               '-xr!*.tmp','-xr!*.bak','-xr!*.pyc','-xr!*.autosave','-xr!*.blend[0-9]*','-xr!.git'
    & $SevenZip a -t7z -mx=5 -mmt=6 -bso0 -bsp0 @exclude $temp @folders
    if ($LASTEXITCODE) { throw 'Could not build project.7z.' }
    & $SevenZip t -bsp0 $temp
    if ($LASTEXITCODE) { throw 'Archive integrity test failed.' }

    $digest = (Get-FileHash -LiteralPath $temp -Algorithm SHA256).Hash.ToLowerInvariant()
    $archive = Join-Path $root 'project.7z'
    if (Test-Path -LiteralPath $archive) {
        [IO.File]::Replace($temp, $archive, [NullString]::Value)
    } else {
        Move-Item -LiteralPath $temp -Destination $archive
    }
    Write-Host "project.7z SHA-256 $digest"
    Write-Host 'Verify the upload before changing the public download URL in data/project_package.xml.'
} finally {
    if ($temp -and (Test-Path -LiteralPath $temp)) { Remove-Item -LiteralPath $temp }
    Pop-Location
}
