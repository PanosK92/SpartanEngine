param([Parameter(Mandatory)][ValidateSet('d3d12', 'vulkan', 'webgpu')][string]$Api)

$ErrorActionPreference = 'Stop'
# Only the DLLs staged by setup belong in the release. The rest of third_party
# contains the development SDKs, import libraries and dependency archives.
$files = @("spartan_$Api.exe", 'data')
$files += Get-ChildItem -LiteralPath third_party -File -Filter '*.dll' | ForEach-Object { "third_party/$($_.Name)" }
if ($Api -ne 'vulkan') {
    $files += 'third_party/d3d12/D3D12Core.dll', 'third_party/d3d12/d3d12SDKLayers.dll'
}
if ($Api -eq 'webgpu') { $files += 'tint.exe' }
if (Test-Path -LiteralPath steam_appid.txt) { $files += 'steam_appid.txt' }
tar.exe -a -cf "spartan_windows_$Api.zip" @files
if ($LASTEXITCODE) { throw "Failed to package the $Api runtime." }
