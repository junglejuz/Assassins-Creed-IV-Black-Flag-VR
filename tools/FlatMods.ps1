# AC4VR: move the flat 3D / ReShade DLLs out of the way for VR, or put them back (as found 2026-11-20, FIX_CHANGES.md).
# usage: FlatMods.ps1 -Off   (VR ready)   |   FlatMods.ps1 -On   (restore geo-11 + ReShade)   |   FlatMods.ps1 (status)
param([switch]$Off, [switch]$On)
$ErrorActionPreference = 'Stop'
$g = "E:\Games\Steam\steamapps\common\Assassin's Creed IV Black Flag"
$hold = Join-Path $g 'ac4vr\flat_mods_off'
$files = 'd3d11.dll', 'nvapi.dll', 'nvapi64.dll', 'dxgi.dll'   # geo-11 / 3Dmigoto proxies + ReShade 6.8
if (Get-Process AC4BFSP -ErrorAction SilentlyContinue) { throw 'Close the game first.' }
if ($Off) {
    New-Item -ItemType Directory -Force $hold | Out-Null
    foreach ($f in $files) { if (Test-Path "$g\$f") { Move-Item "$g\$f" "$hold\$f" -Force; "moved out: $f" } }
} elseif ($On) {
    foreach ($f in $files) { if (Test-Path "$hold\$f") { Move-Item "$hold\$f" "$g\$f" -Force; "restored: $f" } }
}
foreach ($f in $files) { '{0,-12} game folder: {1,-5} held: {2}' -f $f, (Test-Path "$g\$f"), (Test-Path "$hold\$f") }
