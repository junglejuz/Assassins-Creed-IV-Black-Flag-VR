<#
  Assassin's Creed IV Black Flag VR uninstaller. The installer copies it into the game folder (next to AC4BFSP.exe).
  Removes the mod and the shortcuts, puts back anything the installer moved aside (a 3D-vision fix, ReShade, another mod's
  version.dll / xinput1_3.dll) and deletes the mod's own VR settings, logs and pictures (%LOCALAPPDATA%\AC4VR).
  Optional: -GameDir "<folder with AC4BFSP.exe>" -Yes (no questions) -KeepSettings (keep the VR settings, e.g. to
  reinstall) -DataDir "<mod data folder>" -KeepShortcuts -KeepSelf (practice runs)
#>
param([string]$GameDir, [string]$DataDir, [switch]$Yes, [switch]$KeepSettings, [switch]$KeepShortcuts, [switch]$KeepSelf)

$ErrorActionPreference = 'Stop'
function Say([string]$text, [string]$color = 'Gray') { Write-Host $text -ForegroundColor $color }
function Fail([string]$text) { Write-Host ''; Write-Host "  STOPPED: $text" -ForegroundColor Red; Write-Host ''; exit 1 }
$Here = [IO.Path]::GetDirectoryName($MyInvocation.MyCommand.Path)
$Name = "Assassin's Creed IV Black Flag VR"
$Exe = 'AC4BFSP.exe'
$Ours = @{ 'version.dll' = '[ac4vr-proxy]'; 'xinput1_3.dll' = 'BVR_SetPostGetStateHook' }
function Has-Text([string]$path, [string]$text) { (Test-Path -LiteralPath $path) -and [IO.File]::ReadAllText($path, [Text.Encoding]::GetEncoding(28591)).Contains($text) }

Write-Host ''
Write-Host "  $Name - uninstaller" -ForegroundColor White
Write-Host '  -----------------------------------------------'
if (-not $GameDir) {
    if (Test-Path -LiteralPath (Join-Path $Here $Exe)) { $GameDir = $Here }
    else {
        try {
            $root = ((Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction Stop).SteamPath) -replace '/', '\'
            $libs = @($root)
            $vdf = [IO.Path]::Combine($root, 'steamapps\libraryfolders.vdf')
            if (Test-Path -LiteralPath $vdf) { foreach ($m in [regex]::Matches((Get-Content -LiteralPath $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += ($m.Groups[1].Value -replace '\\\\', '\') } }
            foreach ($l in $libs) {
                $d = [IO.Path]::Combine($l, "steamapps\common\Assassin's Creed IV Black Flag")
                if (Test-Path -LiteralPath ([IO.Path]::Combine($d, $Exe))) { $GameDir = $d; break }
            }
        } catch { }
    }
}
if (-not $GameDir -or -not (Test-Path -LiteralPath (Join-Path $GameDir $Exe))) { Fail 'the game was not found. Run this from the game folder (next to AC4BFSP.exe).' }
if (Get-Process -Name 'AC4BFSP', 'AC4BFMP' -ErrorAction SilentlyContinue) { Fail "Assassin's Creed IV is running. Close it first." }
$GameDir = [IO.Path]::GetFullPath($GameDir)
$bk = Join-Path $GameDir 'BlackFlagVR_backup'
if (-not $DataDir) { $DataDir = Join-Path $env:LOCALAPPDATA 'AC4VR' }
Say "  Game: $GameDir"
if (-not $Yes) {
    $a = Read-Host "  Remove $Name? (y/n)"
    if ($a -notmatch '^[yY]') { Say '  Nothing changed.'; exit 0 }
}

# ---- the mod's files ------------------------------------------------------------------------------
foreach ($n in $Ours.Keys) { $p = Join-Path $GameDir $n; if (Has-Text $p $Ours[$n]) { Remove-Item -LiteralPath $p -Force } }
foreach ($f in 'ac4vr.dll', 'ac4vr.pdb', 'ac4vr_headaim.dll', 'ac4vr_headaim.pdb', "$Name.bat", "$Name (SteamVR).bat") {
    $p = Join-Path $GameDir $f; if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
}
$p = Join-Path $GameDir 'ac4vr'; if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
# Everything the installer moved aside comes back (a 3D-vision fix, ReShade, another mod's DLLs).
$moved = Join-Path $bk 'moved'
if (Test-Path -LiteralPath $moved) {
    foreach ($f in Get-ChildItem -LiteralPath $moved -File) {
        $dst = Join-Path $GameDir $f.Name
        if (-not (Test-Path -LiteralPath $dst)) { Move-Item -LiteralPath $f.FullName -Destination $dst; Say "  $($f.Name) is back." }
    }
}
# The installer kept the untouched game exe if it had to allow it 4 GB of memory.
$origExe = Join-Path $bk 'AC4BFSP.exe.original'
if (Test-Path -LiteralPath $origExe) { Copy-Item -LiteralPath $origExe -Destination (Join-Path $GameDir $Exe) -Force; Remove-Item -LiteralPath $origExe -Force; Say "  $Exe is back as it was." }
Say '  Mod files removed.' Green

# ---- shortcuts ----------------------------------------------------------------------------------------
if (-not $KeepShortcuts) {
    $desk = [Environment]::GetFolderPath('Desktop')
    foreach ($n in "$Name.lnk", "$Name (SteamVR).lnk") { $p = Join-Path $desk $n; if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force } }
    $start = Join-Path ([Environment]::GetFolderPath('Programs')) $Name
    if (Test-Path -LiteralPath $start) { Remove-Item -LiteralPath $start -Recurse -Force }
}

# ---- the mod's own VR settings, logs and pictures ----------------------------------------------------------
if ($KeepSettings) {
    Say "  Your VR settings are kept in $DataDir (-KeepSettings)."
} elseif (Test-Path -LiteralPath $DataDir) {
    Remove-Item -LiteralPath $DataDir -Recurse -Force
    Say '  The mod''s VR settings, logs and pictures are deleted.' Green
}
if ((Test-Path -LiteralPath $bk) -and -not (Get-ChildItem -LiteralPath $bk -Recurse -File)) { Remove-Item -LiteralPath $bk -Recurse -Force }

Write-Host ''
Write-Host "  $Name is removed. Starting the game from Steam plays the normal game." -ForegroundColor White
Write-Host ''
# Remove ourselves when run from the game folder (the .bat deletes itself after this script is gone).
if (-not $KeepSelf -and $Here -eq $GameDir) { Remove-Item -LiteralPath $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue }
