# Install the current AC4VR build into the game folder for a development run (fake headset by default).
# usage: Deploy-Dev.ps1 [-Headset] [-RenderW 1632 -RenderH 1760] [-OutputW 0 -OutputH 0 (DLSS: headset size; Render = input)] [-Flat]
param([switch]$Headset, [switch]$Flat, [int]$RenderW = 1632, [int]$RenderH = 1760, [int]$OutputW = 0, [int]$OutputH = 0)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$g = "E:\Games\Steam\steamapps\common\Assassin's Creed IV Black Flag"
if (Get-Process AC4BFSP -ErrorAction SilentlyContinue) { throw 'Close the game first.' }
if (Test-Path "$g\d3d11.dll") { throw 'geo-11 d3d11.dll is in the game folder: run tools\FlatMods.ps1 -Off first.' }
$v = "$g\version.dll"
if ((Test-Path $v) -and -not (Select-String -Path $v -Pattern 'ac4vr-proxy' -SimpleMatch -Quiet)) { throw "A foreign version.dll is in the game folder - not overwriting it." }
Copy-Item "$root\build\Release\version.dll", "$root\build\Release\ac4vr.dll", "$root\build\Release\xinput1_3.dll" $g -Force
if (Test-Path "$root\build\Release\ac4vr.pdb") { Copy-Item "$root\build\Release\ac4vr.pdb" $g -Force }
if (Test-Path "$root\build\Release\ac4vr_headaim.dll") { Copy-Item "$root\build\Release\ac4vr_headaim.dll" $g -Force }   # head-aim plugin (reloadable)
New-Item -ItemType Directory -Force "$g\ac4vr\DLSS" | Out-Null
if (Test-Path "$root\build64\Release\aa_dlss64.exe") { Copy-Item "$root\build64\Release\*" "$g\ac4vr\DLSS\" -Recurse -Force }
Copy-Item "$root\build\Release\aa_xr_config32.exe" "$g\ac4vr\" -Force -ErrorAction SilentlyContinue
# Launcher (2026-11-21, JJ: "Put the loader for Black Flag VR in the game folder"): .bat files in the game folder, script in ac4vr\.
Copy-Item "$PSScriptRoot\Assassin's Creed IV Black Flag VR.bat", "$PSScriptRoot\Assassin's Creed IV Black Flag VR (SteamVR).bat" $g -Force
Copy-Item "$PSScriptRoot\AC4-Launch-VR.ps1" "$g\ac4vr\Launch-VR.ps1" -Force
$runtime = if ($Headset) { '' } else { "$env:LOCALAPPDATA\ACBVR\xrsim\bvr_xrsim32.json" }
@"
[AC4VR]
VR=$(if ($Flat) { 0 } else { 1 })
RenderW=$RenderW
RenderH=$RenderH
RuntimeJson=$runtime
$(if ($OutputW -gt 0) { "OutputW=$OutputW`r`nOutputH=$OutputH" })
"@ | Set-Content "$g\ac4vr\launch.ini" -Encoding ascii
Get-ChildItem "$g\version.dll", "$g\ac4vr.dll" | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize
Get-Content "$g\ac4vr\launch.ini"
