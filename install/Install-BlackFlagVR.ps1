<#
  Assassin's Creed IV Black Flag VR installer.

  Double-click Install-BlackFlagVR.bat. It finds the game, copies the mod into the game folder, copies the tested VR
  settings (first install only) and makes the "Assassin's Creed IV Black Flag VR" shortcuts. A 3D-vision fix (d3d11.dll)
  or a ReShade dxgi.dll in the game folder stops the VR mod from working: they are moved into a backup folder and come
  back when you uninstall. The game's own graphics settings are not changed. Uninstall-BlackFlagVR.bat (copied into the
  game folder) undoes everything.

  Optional: -GameDir "<folder with AC4BFSP.exe>" -DataDir "<mod data folder>" (practice runs; default
            %LOCALAPPDATA%\AC4VR) -Yes -NoShortcuts
#>
param([string]$GameDir, [string]$DataDir, [switch]$Yes, [switch]$NoShortcuts)

$Mod = @{
    Name        = "Assassin's Creed IV Black Flag VR"
    Exe         = 'AC4BFSP.exe'
    # Steam build 11650134 as Steam installs it (first), and JJ's development copy (a 2023 frame-cap patch: 13 bytes in the game
    # timer; the mod now removes that cap itself, NOCAP). Code is identical everywhere else (byte diff 2026-11-26).
    ExeSha256   = @('BC11AD7924E1ECA7363EE86AA3332C05386D0A05896C0B7370131DAEE9AB5150', '732AAE5679D068EE58736C35D2627473EB6ED34B28A1AE3B11076D7AD3212ACD')
    # The same files with the large-address flag cleared and the header checksum zeroed: 4GB patch tools change only those two
    # fields, so an unpatched or re-patched copy of the same Steam build matches one of these (2026-11-26, player report).
    ExeCoreSha  = @('A987338007B1B66DD1E804B2505A6B4D7E4CA3E7EAF1C4130DA500844A4A30BF', 'A61B5AA88C838CF100840F206FFD3F9DD762DB466E496A222D685955CD055D4B')
    SteamFolder = "Assassin's Creed IV Black Flag"                                          # under steamapps\common
    Backup      = 'BlackFlagVR_backup'                                                       # in the game folder
}

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
function Say([string]$text, [string]$color = 'Gray') { Write-Host $text -ForegroundColor $color }
function Step([string]$text) { Write-Host ''; Write-Host "  $text" -ForegroundColor Cyan }
function Fail([string]$text) { Write-Host ''; Write-Host "  STOPPED: $text" -ForegroundColor Red; Write-Host ''; exit 1 }
$Here = [IO.Path]::GetDirectoryName($MyInvocation.MyCommand.Path)
function Has-Text([string]$path, [string]$text) { (Test-Path -LiteralPath $path) -and [IO.File]::ReadAllText($path, [Text.Encoding]::GetEncoding(28591)).Contains($text) }
# Our files carry these texts: the loader "[ac4vr-proxy]", the pad proxy the name of the hook it offers the mod.
$Ours = @{ 'version.dll' = '[ac4vr-proxy]'; 'xinput1_3.dll' = 'BVR_SetPostGetStateHook' }

# ---- finding the game -------------------------------------------------------------------------------
function Find-SteamGameDir {
    $roots = @()
    foreach ($key in 'HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam') {
        try {
            $p = Get-ItemProperty $key -ErrorAction Stop
            if ($p.SteamPath) { $roots += ($p.SteamPath -replace '/', '\') }
            if ($p.InstallPath) { $roots += $p.InstallPath }
        } catch { }
    }
    $libs = @()
    foreach ($r in ($roots | Select-Object -Unique)) {
        $libs += $r
        $vdf = [IO.Path]::Combine($r, 'steamapps\libraryfolders.vdf')
        if (Test-Path -LiteralPath $vdf) {
            foreach ($m in [regex]::Matches((Get-Content -LiteralPath $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += ($m.Groups[1].Value -replace '\\\\', '\') }
        }
    }
    foreach ($lib in ($libs | Select-Object -Unique)) {
        # [IO.Path]::Combine + Test-Path -LiteralPath: Steam keeps libraries on unplugged drives in its list (Join-Path throws there).
        $dir = [IO.Path]::Combine($lib, 'steamapps\common\' + $Mod.SteamFolder)
        if (Test-Path -LiteralPath ([IO.Path]::Combine($dir, $Mod.Exe))) { return $dir }
    }
    return $null
}
function Select-Folder([string]$description) {
    $f = New-Object System.Windows.Forms.Form; $f.TopMost = $true
    $d = New-Object System.Windows.Forms.FolderBrowserDialog; $d.Description = $description
    if ($d.ShowDialog($f) -eq [System.Windows.Forms.DialogResult]::OK) { return $d.SelectedPath }
    return $null
}

# =================================================================================================
Write-Host ''
Write-Host "  Assassin's Creed IV Black Flag VR - installer" -ForegroundColor White
Write-Host '  ---------------------------------------------'

# ---- 1. the game ---------------------------------------------------------------------------------
Step "1. Finding Assassin's Creed IV Black Flag"
if (-not $GameDir) { $GameDir = Find-SteamGameDir }
while (-not $GameDir -or -not (Test-Path -LiteralPath (Join-Path $GameDir $Mod.Exe))) {
    if ($Yes) { Fail 'the game was not found. Run the installer again with -GameDir "<folder with AC4BFSP.exe>".' }
    Say "  Could not find the game by itself. Please pick its folder (for example ...\steamapps\common\Assassin's Creed IV Black Flag)." Yellow
    $GameDir = Select-Folder "Pick the Assassin's Creed IV Black Flag folder (the one with AC4BFSP.exe)"
    if (-not $GameDir) { Fail 'no game folder was picked.' }
    if (-not (Test-Path -LiteralPath (Join-Path $GameDir $Mod.Exe))) { Say '  AC4BFSP.exe is not in that folder. Try again.' Yellow; $GameDir = $null }
}
if (Get-Process -Name 'AC4BFSP', 'AC4BFMP' -ErrorAction SilentlyContinue) { Fail "Assassin's Creed IV is running. Close it, then run the installer again." }
$GameDir = [IO.Path]::GetFullPath($GameDir)
Say "  Game: $GameDir"
$exePath = Join-Path $GameDir $Mod.Exe
$exeHash = (Get-FileHash -LiteralPath $exePath).Hash
$exeBytes = [IO.File]::ReadAllBytes($exePath)
$pe = [BitConverter]::ToInt32($exeBytes, 0x3C)
$laa = ([BitConverter]::ToUInt16($exeBytes, $pe + 22) -band 0x20) -ne 0
if ($exeHash -notin $Mod.ExeSha256) {
    # Compare without the large-address flag and the header checksum (the only fields a 4GB patch tool changes).
    $core = [byte[]]$exeBytes.Clone()
    $c = [BitConverter]::ToUInt16($core, $pe + 22) -band 0xFFDF; $core[$pe + 22] = $c -band 0xFF; $core[$pe + 23] = $c -shr 8
    for ($i = 0; $i -lt 4; $i++) { $core[$pe + 88 + $i] = 0 }
    $sha = [Security.Cryptography.SHA256]::Create()
    $coreHash = -join ($sha.ComputeHash($core) | ForEach-Object { $_.ToString('X2') })
    if ($coreHash -notin $Mod.ExeCoreSha) {
        Say "  AC4BFSP.exe: $([math]::Round($exeBytes.Length / 1MB, 1)) MB, dated $((Get-Item -LiteralPath $exePath).LastWriteTime.ToString('yyyy-MM-dd')), SHA256 $exeHash" Yellow
        Fail "this copy of the game is a different version from the one the mod was made for (the current Steam version, AC4BFSP.exe dated 2023-11-15). If Steam's 'Verify integrity of game files' does not help, please send the yellow line above to the mod page. Nothing was changed."
    }
}
if (-not $DataDir) { $DataDir = Join-Path $env:LOCALAPPDATA 'AC4VR' }

# ---- 2. files in the way --------------------------------------------------------------------------
Step '2. Checking the game folder'
$bk = Join-Path $GameDir $Mod.Backup
function Save-Aside([string]$name, [string]$why) {
    $p = Join-Path $GameDir $name
    if (-not (Test-Path -LiteralPath $p)) { return }
    New-Item -ItemType Directory -Force (Join-Path $bk 'moved') | Out-Null
    $dst = Join-Path $bk "moved\$name"
    if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $p -Force } else { Move-Item -LiteralPath $p -Destination $dst }
    Say "  $name ($why) was moved to $($Mod.Backup)\moved - it comes back when you uninstall." Yellow
}
# A version.dll / xinput1_3.dll that is not ours (another mod): keep it, the uninstaller puts it back.
foreach ($name in $Ours.Keys) { if ((Test-Path -LiteralPath (Join-Path $GameDir $name)) -and -not (Has-Text (Join-Path $GameDir $name) $Ours[$name])) { Save-Aside $name 'from another mod' } }
# A 3D-vision fix (3Dmigoto / geo-11) or ReShade hooks the game's graphics before the VR mod can, and the VR picture never starts.
if (Test-Path -LiteralPath (Join-Path $GameDir 'd3d11.dll')) { Save-Aside 'd3d11.dll' 'a 3D-vision fix'; foreach ($n in 'nvapi.dll', 'nvapi64.dll') { Save-Aside $n 'part of the 3D-vision fix' } }
if (Test-Path -LiteralPath (Join-Path $GameDir 'dxgi.dll')) { Save-Aside 'dxgi.dll' 'ReShade or another graphics add-on' }
Say '  Ready.' Green

# ---- 3. the mod ---------------------------------------------------------------------------------
Step '3. Copying the mod into the game folder'
# The mod was built and tested with the game allowed 4 GB of memory (the large-address flag; VR needs more than the stock 2 GB).
# Set it if this copy lacks it; the untouched exe is kept in the backup folder and the uninstaller puts it back.
if (-not $laa) {
    New-Item -ItemType Directory -Force $bk | Out-Null
    $orig = Join-Path $bk 'AC4BFSP.exe.original'
    if (-not (Test-Path -LiteralPath $orig)) { Copy-Item -LiteralPath $exePath -Destination $orig }
    $c = [BitConverter]::ToUInt16($exeBytes, $pe + 22) -bor 0x20; $exeBytes[$pe + 22] = $c -band 0xFF; $exeBytes[$pe + 23] = $c -shr 8
    # The header checksum is left as it is (Windows ignores it for programs; the Steam file's own value is not the computed one).
    [IO.File]::WriteAllBytes($exePath, $exeBytes)
    Say '  AC4BFSP.exe may now use 4 GB of memory (original kept in BlackFlagVR_backup).'
}
$files = @('version.dll', 'ac4vr.dll', 'ac4vr_headaim.dll', 'xinput1_3.dll', "Assassin's Creed IV Black Flag VR.bat",
           "Assassin's Creed IV Black Flag VR (SteamVR).bat", 'Uninstall-BlackFlagVR.bat', 'Uninstall-BlackFlagVR.ps1')
foreach ($f in $files) {
    if (-not (Test-Path -LiteralPath (Join-Path $Here $f))) { Fail "$f is missing from the download. Unpack the whole zip and run the installer from there." }
}
if (-not (Test-Path -LiteralPath (Join-Path $Here 'files\ac4vr\Launch-VR.ps1'))) { Fail 'files\ac4vr is missing from the download. Unpack the whole zip and run the installer from there.' }
foreach ($f in $files) { Copy-Item -LiteralPath (Join-Path $Here $f) -Destination (Join-Path $GameDir $f) -Force }
$modDir = Join-Path $GameDir 'ac4vr'
New-Item -ItemType Directory -Force $modDir | Out-Null
Copy-Item -Path (Join-Path $Here 'files\ac4vr\*') -Destination $modDir -Recurse -Force
# launch.ini: VR off until the launcher switches it on (a plain Steam start stays the normal game).
$launchIni = Join-Path $modDir 'launch.ini'
if (-not (Test-Path -LiteralPath $launchIni)) { [IO.File]::WriteAllText($launchIni, "[AC4VR]`r`nVR=0`r`n") }
Say '  Mod files copied.' Green

# ---- 4. the mod's tested settings (first install only: never over the player's own) --------------------------
New-Item -ItemType Directory -Force $DataDir | Out-Null
$settings = Join-Path $DataDir 'ac4vr.ini'
if (-not (Test-Path -LiteralPath $settings)) {
    Copy-Item -LiteralPath (Join-Path $Here 'files\ac4vr.ini') -Destination $settings
    Say '  Tested VR settings copied (change them later in the in-game VR menu).' Green
} else {
    Say '  Your VR settings from an earlier install are kept.'
}

# ---- 5. shortcuts -----------------------------------------------------------------------------------
if (-not $NoShortcuts) {
    Step '4. Making the shortcuts'
    $ws = New-Object -ComObject WScript.Shell
    $places = @([Environment]::GetFolderPath('Desktop'), (Join-Path ([Environment]::GetFolderPath('Programs')) $Mod.Name))
    New-Item -ItemType Directory -Force $places[1] | Out-Null
    foreach ($p in $places) {
        foreach ($s in @(@($Mod.Name, "$($Mod.Name).bat"), @("$($Mod.Name) (SteamVR)", "$($Mod.Name) (SteamVR).bat"),
                         @("Uninstall $($Mod.Name)", 'Uninstall-BlackFlagVR.bat'))) {
            if ($p -eq $places[0] -and $s[0] -like 'Uninstall*') { continue }   # the desktop gets the two launchers only
            $lnk = $ws.CreateShortcut((Join-Path $p ($s[0] + '.lnk')))
            $lnk.TargetPath = Join-Path $GameDir $s[1]
            $lnk.WorkingDirectory = $GameDir
            $lnk.IconLocation = (Join-Path $GameDir $Mod.Exe) + ',0'
            $lnk.Save()
        }
    }
    Say "  `"$($Mod.Name)`" is on your desktop and in the Start menu." Green
}

Write-Host ''
Write-Host "  Done. Start your PC VR software, then start the game with the `"$($Mod.Name)`" shortcut." -ForegroundColor White
Write-Host '  In the game, hold both thumbsticks down (or press F10) for the VR menu.'
Write-Host '  Starting the game from Steam as usual still plays the normal game.'
Write-Host ''
