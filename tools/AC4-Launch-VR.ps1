# Assassin's Creed IV Black Flag VR launcher (ported from ACBVR 2026-11-21). Installed as <game>\ac4vr\Launch-VR.ps1, started by
# "<game>\Assassin's Creed IV Black Flag VR.bat" (or the SteamVR .bat with -SteamVR).
# Asks the headset for its picture size, writes <game>\ac4vr\launch.ini (read by the mod in BOTH game processes - the game
# restarts itself through Ubisoft Connect, which drops this window's environment), starts the game through Steam, and switches
# VR off again when the game has closed, so a plain Steam launch stays flat.
param([switch]$SteamVR)
$ErrorActionPreference = 'Stop'
$mod  = $PSScriptRoot
$game = Split-Path $mod -Parent
$ini  = Join-Path $mod 'launch.ini'
$settings = Join-Path $env:LOCALAPPDATA 'AC4VR\ac4vr.ini'
foreach ($f in 'version.dll', 'ac4vr.dll') { if (!(Test-Path -LiteralPath (Join-Path $game $f))) { throw "A mod file is missing from the game folder ($f). Install the mod again." } }
foreach ($f in 'aa_xr_config32.exe') { if (!(Test-Path -LiteralPath (Join-Path $mod $f))) { throw "A mod file is missing from the ac4vr folder ($f). Install the mod again." } }
$exe = Join-Path $game 'AC4BFSP.exe'
$known = @('BC11AD7924E1ECA7363EE86AA3332C05386D0A05896C0B7370131DAEE9AB5150',   # Steam build 11650134 as Steam installs it
           '732AAE5679D068EE58736C35D2627473EB6ED34B28A1AE3B11076D7AD3212ACD')   # JJ's 2023 frame-cap-patched copy (2026-11-26)
if ((Get-FileHash -LiteralPath $exe).Hash -notin $known) { Write-Warning 'This copy of the game differs from the one the mod was made for (Steam). The mod checks the game code itself and stays flat if it does not match.' }
$games = @(Get-Process -ErrorAction SilentlyContinue | Where-Object ProcessName -Match '^(AC4BFSP|AC4BFMP|ACBSP|ACBMP|ACUnity|ACOrigins|ShippingPC-BmGame|BatmanOrigins|BatmanAC|BatmanAK|sekiro|DarkSoulsIII|armoredcore6|starwarsbattlefrontii|farcry3|fc3_d3d11)$')
if ($games.Count) { throw "Close the running game first: $($games.ProcessName -join ', ')" }

function Find-SteamVR32 {
    $candidates = @()
    try { $active = (Get-Content -Raw (Join-Path $env:LOCALAPPDATA 'openvr/openvrpaths.vrpath') | ConvertFrom-Json).runtime[0]; if ($active) { $candidates += Join-Path $active 'steamxr_win32.json' } } catch {}
    $steam = (Get-ItemProperty 'HKCU:/SOFTWARE/Valve/Steam' -ErrorAction SilentlyContinue).SteamPath
    if ($steam) { $candidates += Join-Path $steam 'steamapps/common/SteamVR/steamxr_win32.json' }
    $candidates += Join-Path (Split-Path $game -Parent) 'SteamVR/steamxr_win32.json'
    $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
}
$runtimeJson = ''
if ($SteamVR) {
    $runtimeJson = Find-SteamVR32
    if (!$runtimeJson) { throw 'SteamVR was not found. Install SteamVR from Steam and start it once, then try again.' }
    $env:XR_RUNTIME_JSON = $runtimeJson
}
$query = Join-Path $mod 'aa_xr_config32.exe'
$recommend = & $query
# Exit 4 = the PC's VR software has no 32-bit OpenXR runtime (Pimax): use SteamVR's 32-bit one for this launch only.
if ($LASTEXITCODE -eq 4 -and !$SteamVR) {
    $runtimeJson = Find-SteamVR32
    if ($runtimeJson) { Write-Host "Your VR software has no 32-bit OpenXR runtime - using SteamVR's for this launch."; $env:XR_RUNTIME_JSON = $runtimeJson; $recommend = & $query }
}
if ($LASTEXITCODE -ne 0) { throw 'The headset could not be asked for its picture size. Start your PC VR software, connect the headset, then start this shortcut again.' }
$size = $recommend | ConvertFrom-Json

# Player settings (the in-headset PICTURE section saves them and applies them live): DLSS mode, and the resolution used when
# DLSS is off (percent of the headset size). The headset images are always the headset's own size.
$dlss = 3; $pct = 100
if (Test-Path -LiteralPath $settings) {
    $text = [IO.File]::ReadAllText($settings)
    $m = [regex]::Match($text, '(?im)^DLSSMode\s*=\s*([0-5])\s*$'); if ($m.Success) { $dlss = [int]$m.Groups[1].Value }
    $m = [regex]::Match($text, '(?im)^NoDLSSPercent\s*=\s*([0-9]+)\s*$'); if ($m.Success) { $pct = [Math]::Max(40, [Math]::Min(120, [int]$m.Groups[1].Value)) }
}
$fraction = if ($dlss -ge 1) { @(1.0, .77, (2.0 / 3.0), .58, .5)[$dlss - 1] } else { $pct / 100.0 }
$rw = [int]([Math]::Floor($size.width * $fraction / 2) * 2); $rh = [int]([Math]::Floor($size.height * $fraction / 2) * 2)
$lines = @('[AC4VR]', 'VR=1', "RenderW=$rw", "RenderH=$rh", "OutputW=$($size.width)", "OutputH=$($size.height)", "RuntimeJson=$runtimeJson")
if (Test-Path -LiteralPath $ini) { Copy-Item -LiteralPath $ini -Destination "$ini.bak" -Force }
$lines | Set-Content -LiteralPath $ini -Encoding ascii
$dlssText = @('off', 'DLAA', 'Ultra Quality', 'Quality', 'Balanced', 'Performance')[$dlss]
Write-Host "Assassin's Creed IV Black Flag VR: $($size.runtime), headset $($size.width)x$($size.height), game picture ${rw}x${rh} (DLSS $dlssText$(if ($dlss -eq 0) { ", $pct %" }))."
Write-Host 'Starting the game through Steam (Ubisoft Connect may open first). In the game, hold both thumbsticks down (or press F10) for the VR menu.'
Write-Host 'Leave this window open: it switches VR off again when the game closes, so a normal Steam launch stays flat.'

function Set-VrOff { try { $t = [IO.File]::ReadAllText($ini); [IO.File]::WriteAllText($ini, ($t -replace '(?im)^VR\s*=\s*1\s*$', 'VR=0')); Write-Host 'VR switched off for normal launches.' } catch { Write-Warning "Could not switch VR off in $ini : $_" } }
try {
    Start-Process 'steam://rungameid/242050'
    $t0 = Get-Date
    while (!(Get-Process AC4BFSP -ErrorAction SilentlyContinue)) {
        if (((Get-Date) - $t0).TotalSeconds -gt 180) { throw 'The game did not start within 3 minutes (is Steam running and signed in?).' }
        Start-Sleep -Seconds 1
    }
    # The game restarts itself once through Ubisoft Connect (the first copy quits within a second). 2026-11-26, JJ: "not launching
    # in VR from the short-cut launcher" - Ubisoft Connect took longer than the old 10 s to start the second copy, VR was already
    # switched off and the game came up flat. Until a copy has run for 30 s, wait up to 2 minutes for the restart; after a real
    # session ends, switch off 10 s later as before.
    $gone = $null; $since = $null; $played = $false
    while ($true) {
        if (Get-Process AC4BFSP -ErrorAction SilentlyContinue) {
            $gone = $null; if (!$since) { $since = Get-Date }
            if (((Get-Date) - $since).TotalSeconds -ge 30) { $played = $true }
        } else {
            $since = $null
            if (!$gone) { $gone = Get-Date }
            elseif (((Get-Date) - $gone).TotalSeconds -ge ($(if ($played) { 10 } else { 120 }))) { break }
        }
        Start-Sleep -Seconds 1
    }
} finally {
    if (!(Get-Process AC4BFSP -ErrorAction SilentlyContinue)) { Set-VrOff }
}