<p align="center"><img src="https://cdn.cloudflare.steamstatic.com/steam/apps/242050/capsule_616x353.jpg" alt="Assassin's Creed IV Black Flag" width="616"></p>

# Assassin's Creed IV Black Flag VR

A mod that lets you play **Assassin's Creed IV Black Flag** (the original 2013 PC game, Steam) in PC VR, in full stereo 3D with head
tracking. Free, not for sale.

![Havana in the headset](images/havana-courtyard.jpg)

## What it does

- **Real stereo 3D.** The game draws each eye itself from the same moment of the game: it draws the left eye, holds the world still,
  then draws the right eye. Both eyes see exactly the same scene, from their own position, so depth is correct everywhere, from Edward
  to the horizon.
- **Head tracking.** Look around freely; the camera follows your head. Each eye gets the headset's own lens shape and picture size.
- **Aim with your head.** While you hold the aim button, the camera and Edward's gun follow where you look. Let go and the camera goes
  back to the game's own view. You can switch it off in the VR menu (View > Aim with your head).
- **The gun's reticle sits in the world**, on whatever you are aiming at and at its depth, so you can see where the shot will land.
- **DLSS for each eye** (NVIDIA RTX graphics cards): sharper and faster than the game's own resolution. You choose the mode in the VR menu.
- **Optional frame doubling (AFW)**: fills in every other frame from the last one, for a smoother picture on slower PCs. Off by default.
- **HUD and menus you can read.** The HUD floats in front of you at a comfortable depth. The pause screen and the map open on a
  steady floating panel. Markers sit on the objects they point at, at the right depth. Loot and skinning pop-ups appear in 3D
  next to Edward, with their banners.
- **Loading screens in 3D** (the Animus hologram), steady and sharp.
- **Play on a big 3D screen**: an optional mode that shows the game on a large floating screen instead of around you. You can switch it
  on and off while you play. With "Lean to look around" on, moving your head looks around the screen like a window, while turning
  your head never turns the camera.
- **In-headset VR menu**: hold both thumbsticks down (or press F10) for settings: DLSS, picture size, HUD size and distance, and more.
  Your settings are saved.
- Lens flares, raindrops on the lens and the dirt on the lens are removed (they cannot be seen properly in stereo).

![Left and right eye](images/stereo-pair.jpg)
*The two eyes from one moment of the game (left and right picture).*

## What you need

- **Assassin's Creed IV Black Flag on Steam** (the current Steam version; the installer checks it).
- A **PC VR headset** and the software you use for PC VR games (for example Virtual Desktop, SteamVR or the Meta Quest Link app).
  Tested with a Meta Quest 3 through Virtual Desktop.
- An **Xbox-style gamepad**, as for the normal game.
- For DLSS: an NVIDIA RTX graphics card. Tested on an RTX 4070 Ti: about 60 stereo frames per second at the Quest 3's full resolution
  (DLSS Balanced).

## Install

1. Download **BlackFlagVR-AC4.zip** from the [latest release](../../releases/latest) and unpack it (right-click > Extract All, or 7-Zip).
2. Double-click **Install-BlackFlagVR.bat**. If Windows SmartScreen asks, choose *More info* > *Run anyway*.
   The installer finds the game, puts the mod into the game folder and makes an **Assassin's Creed IV Black Flag VR** shortcut on
   your desktop. You do not copy anything into the game folder yourself.
3. Make sure your headset software is the PC's active OpenXR runtime (Virtual Desktop, SteamVR and Meta Quest Link each have a setting for this).
4. Start your headset software, then start the game with the **Assassin's Creed IV Black Flag VR** shortcut. Leave the small window
   it opens running while you play.

Starting the game from Steam as usual still plays the normal flat game.

A 3D-vision fix (3Dmigoto / geo-11) or ReShade in the game folder stops the VR mod from starting. The installer moves them into
`BlackFlagVR_backup` in the game folder, and the uninstaller puts them back.

A second shortcut, **Assassin's Creed IV Black Flag VR (SteamVR)**, starts the mod with SteamVR whatever your active runtime is. It has
not been tested yet.

## Known issues

- When you start aiming, Edward raises his gun during the camera zoom but only turns it to where you are looking once the reticle
  appears.
- After firing with the camera tilted up or down, the camera can kick up briefly.

## Uninstall

Run **Uninstall-BlackFlagVR.bat** in the game folder (or *Uninstall Assassin's Creed IV Black Flag VR* in the Start menu). It removes
the mod and the shortcuts and puts back anything the installer moved aside.

## Troubleshooting

| Problem | What to do |
|---|---|
| "The headset could not be asked for its picture size" | Start your PC VR software and connect the headset first, then start the shortcut again. |
| The game starts flat on the monitor | Start it with the VR shortcut, not from Steam. Check that no 3D-vision fix or ReShade was copied back into the game folder. |
| The installer says the game is a different version | The mod only works with the current Steam version of the game. Run Steam's "Verify integrity of game files" and install again (since 0.1.2 the untouched Steam file is accepted, as well as a 4 GB-patched copy). If it still stops, open an issue with the yellow line the installer shows. |
| Ubisoft Connect asks you to sign in | That is the game's own launcher; sign in and the game continues into VR. |

## More pictures

![A street in Havana](images/havana-street.jpg)
![Havana square](images/havana-square.jpg)

## Credits

Built on [bioshock-vr](https://github.com/mohamad-balouza/bioshock-vr) (mohamad-balouza, MIT), MinHook, Dear ImGui and the Khronos
OpenXR SDK. The per-eye DLSS method follows the [Luma Framework](https://github.com/Filoppi/Luma-Framework) (Filippo Tarpini,
"Garamond"). NVIDIA DLSS is © NVIDIA Corporation. Full list and licences: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
The game banner at the top is shown from Steam. Assassin's Creed is a trademark of Ubisoft; this mod is not made or endorsed by Ubisoft.
