# Mount & Blade: Warband Vita

![Platform](https://img.shields.io/badge/platform-PS%20Vita-003791)
![Game version](https://img.shields.io/badge/Android-1.071-green)
![Release](https://img.shields.io/badge/release-v1.0.1-brightgreen)

*Calradia is calling...*

[![Mount & Blade: Warband running on a PS Vita](screenshots/main-menu.png)](https://youtu.be/6B75ky1CBkw)

*Click the image to watch the release trailer on YouTube.*

[English](#english) | [Türkçe](#türkçe)

---

## English

Contents: [What you need](#what-you-need) | [Installation](#installation) | [Controls](#controls) |
[FAQ](#faq) | [Known issues](#known-issues) | [Reporting issues](#reporting-issues) |
[Building](BUILDING.md) | [Changelog](CHANGELOG.md)

An unofficial native port of **Mount & Blade: Warband** for the PlayStation Vita, based on the
original Android / NVIDIA SHIELD version (1.071, package `com.taleworlds.mbwarband`).

The port runs the original ARMv7 game engine (`libMBExpMobile.so`) natively on the PS Vita through
a shared library loader (so-loader), with platform-specific adaptations and optimisations for the
Vita's hardware. Android system calls are replaced with Vita ones and the game draws through
vitaGL. It does not emulate an Android device and is not a streaming solution.

An AI-assisted port by **ShadowKing**. Non-commercial: free, no donations.

> [!IMPORTANT]
> This project does not distribute the original game executable, libraries or assets. You must
> provide your own legally obtained copy of the supported Android version.

The VPK contains the port's code, a first-start installer, button pictures and a font.
The game itself comes from your own copy: its APK and OBB files.

- Single player: campaign (Native) with saving, loading and autosaves, Custom Battle, tutorial.
  No multiplayer.
- Languages: English and Turkish, both tested on the Vita.
- Not affiliated with or endorsed by TaleWorlds Entertainment.

### Screenshots

Taken on a PS Vita 1000.

| | |
|:---:|:---:|
| ![Main menu](screenshots/main-menu.png)<br>Main menu | ![Field battle](screenshots/field-battle.png)<br>Field battle |
| ![Village battle](screenshots/village-battle.png)<br>Village battle | ![Snow at sunset](screenshots/snow-sunset.png)<br>Snow at sunset after a battle |
| ![Talking to a lord](screenshots/lord-dialogue.png)<br>Talking to a lord | ![Controls screen](screenshots/controls.png)<br>Controls screen with Vita buttons |
| ![Town street](screenshots/town-street.png)<br>Town street | ![World map](screenshots/world-map.png)<br>World map: Dhirim |
| ![Calradia map](screenshots/calradia-map.png)<br>Calradia, zoomed out | ![Custom Battle setup](screenshots/custom-battle-setup.png)<br>Custom Battle setup |
| ![Face editor](screenshots/face-editor.png)<br>Character creation: face editor | ![Choosing a banner](screenshots/banner.png)<br>Choosing a banner |
| ![Village menu](screenshots/village-menu.png)<br>Village menu | ![Battle result](screenshots/battle-result.png)<br>Battle result |

### What you need

- **A PS Vita with HENkaku and VitaShell.** Tested on a PS Vita 1000 (OLED), firmware 3.60,
  HENkaku Enso. Other models and firmwares are untested.
- **The kubridge plugin by bythos14, release v0.3.1_hotfix or newer**, from
  [github.com/bythos14/kubridge/releases](https://github.com/bythos14/kubridge/releases). The older
  kubridge v0.1 by TheFloW does not work: it lacks `kuKernelMemProtect`, which the port needs.
  Copy `kubridge.skprx` to `ur0:tai/` and add its path under the `*KERNEL` line that is already in
  your taiHEN config (do not add a second `*KERNEL` line). The config is `ux0:tai/config.txt` if
  that file exists: taiHEN then does not read `ur0:tai/config.txt`. Otherwise it is
  `ur0:tai/config.txt`. You can edit the file in VitaShell.

  ```
  *KERNEL
  ur0:tai/kubridge.skprx
  ```

  Then reboot the Vita. Without kubridge, or before that reboot, the game does not start: after
  the installer it stops with "Error: kubridge.skprx is not installed."
- **libshacccg.suprx** in `ur0:data/` (or `ur0:data/external/`). The game compiles its shaders
  with it. If you do not have it, the
  [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D/releases/latest) app installs it
  quickly: install its VPK with VitaShell and run it once while the Vita is connected to the
  Internet. Without the file the game shows "libshacccg.suprx is not installed" and stops.
- **Your game files**, from your own copy of Mount & Blade: Warband **1.071 for Android**:
  - **The APK:** one `.apk` file, about 8 MB. Its name does not matter.
  - **The OBB data:** two `.obb` files, `main.40.com.taleworlds.mbwarband.obb` and
    `patch.60.com.taleworlds.mbwarband.obb`. They usually come in a folder or a zip named
    `com.taleworlds.mbwarband`. On an Android device with the game installed, they are in
    `Android/obb/com.taleworlds.mbwarband/`.

  If the game is installed on your own Android device, copy the files from there, for example to a
  PC over USB: the APK (an APK extractor app saves an installed app as an `.apk` file) and the
  files in `Android/obb/com.taleworlds.mbwarband/`.

  You can copy the zip as it is: there is no need to unzip it. Only version 1.071 works (see
  [Checking your files](#checking-your-files)). The main menu shows "v1.158": that is the version
  of the engine inside the Android 1.071 app, not another game version.
- **Free space on ux0:** about 1.3 GB in total. If you copy the zip, it needs about 513 MB more
  until the installer offers to delete it. The installer checks the space before it starts.
- **A charger** for the first start. The installer warns if the battery is low and not charging.

### Installation

Set up kubridge and libshacccg.suprx first (see [What you need](#what-you-need)). After that, all
you need is VitaShell. You do not have to create folders by hand or convert anything on a PC.

1. **Install the game.** Download `warband.vpk` from [Releases](../../releases), copy it to your
   Vita and install it with VitaShell. VitaShell may warn that the package "requests extended
   permissions" and ask whether to continue: answer Yes. The warning is expected for this port.
   The Warband bubble appears on the home screen.
2. **Start the game once.** It creates the folder `ux0:data/warband/install/` and shows
   "APK not found" with that folder's name. Press **Circle** to quit.
   (You can also create the folder yourself in VitaShell and skip this step.)
3. **Copy your game files** into `ux0:data/warband/install/` with VitaShell (FTP or USB): the APK,
   and either the zip, the `com.taleworlds.mbwarband` folder or the two `.obb` files. File names do
   not matter, as long as the APK ends in `.apk` and the zip in `.zip`: the installer recognises the
   files by their content. If you copy the zip, the installer unpacks it first: that adds about 4
   minutes and needs about 513 MB more free space. To skip that, unzip it on a PC and copy the two
   `.obb` files instead.
4. **Start the game again** and leave it on the charger. The installer shows its steps, a progress
   bar and the time left. It also prepares the shaders here. This takes about **4 to 5 minutes**
   and happens only once. If you
   copied the zip, unpacking it comes first and adds about 4 minutes.
5. **Answer the delete question.** At the end the installer asks whether to delete the APK (and
   the zip): **Cross** deletes them, **Circle** keeps them. The game does not need them any more.
   Do not delete the two `.obb` files in `ux0:data/warband/`: the game reads them while you play.
6. **Wait for the first game start.** The very first start writes the model cache to the memory
   card and takes about 1 minute to reach the main menu. Later starts take about 30 seconds.

| | |
|:---:|:---:|
| ![Preparing the game files](screenshots/install-files.png)<br>Step 4: preparing the game files | ![Music and shaders](screenshots/install-music-shaders.png)<br>Step 4: music and shaders |
| ![Delete question](screenshots/install-delete-question.png)<br>Step 5: the delete question | |

Good to know:

- Music and shaders are prepared last. Press **Circle** to skip them and play now. Tracks that are
  not converted yet are silent, and the conversion continues at the next start. Skipped shaders are
  prepared by the game itself, so that game start takes a few minutes longer.
- If the installation is interrupted, start the game again: it continues where it stopped.
- You can also put the files straight into `ux0:data/warband/`. The installer looks in both
  folders.
- Keep the two `.obb` files in `ux0:data/warband/`. The installer moves them there (or unpacks them
  there from the zip), and the game reads them while you play.
- **Repair:** hold **L + R** while starting the game, until the installer screen appears. Every
  converted file is checked and broken ones are rebuilt. If holding L + R does not start the
  repair, create an empty file named `install_repair` in `ux0:data/warband/` (in VitaShell:
  Triangle, New, New file) and start the game.
  Delete the file after the repair: while it is
  there, every start runs the repair.
- Saves are in `ux0:data/warband/Savegames/Native/`.

### What is in ux0:data/warband

- `install/`: the folder for your game files.
- `main.40.com.taleworlds.mbwarband.obb` and `patch.60.com.taleworlds.mbwarband.obb`: the game
  data. Keep them.
- The other files and folders made by the installer: the converted game files.
- `Savegames/Native/`: your saves.
- `rgl_config.txt`: the game's settings.
- `log.txt` and `log_prev.txt`: the logs of the last two runs.
- Empty switch files you can create: `log_off` (no log), `noshadowauto` (no automatic character
  shadows), `reartouch` (rear touch weapon switch, see below) and `install_repair` (repair at every
  start).

### Updating and removing

- **Update:** install the new `warband.vpk` over the old one with VitaShell. Your saves and the
  data in `ux0:data/warband/` stay. [CHANGELOG.md](CHANGELOG.md) lists the changes in each version.
- **Remove:** delete the game like any other app. This does not touch `ux0:data/warband/`. To free
  that space too, delete `ux0:data/warband/` in VitaShell. This also deletes your saves, which are
  in `ux0:data/warband/Savegames/`: copy that folder first if you want to keep them.

### Controls

All physical buttons, no on-screen buttons.

| Vita | Action |
|---|---|
| Left stick | Move; on the world map, pan the camera (the map cursor stays in the centre of the screen) |
| Right stick | Look around (camera); with the game's "Control Attack Direction" option it also sets the attack direction |
| Cross / Circle / Square / Triangle | Gamepad A / B / X / Y. Triangle = Talk / Use. Hold Circle on the world map to wait |
| L / R in menus | Switch panels and tabs |
| L / R elsewhere | In battle: defend / attack |
| START | Menu |
| SELECT (tap) | Back: leave a location, retreat |
| SELECT + L / SELECT + R | Next shield / next weapon |
| SELECT + Down | First-person view |
| SELECT + Up | Zoom |
| D-pad in battle | Left: select troop groups. Right: troop orders (Charge, Hold this position, Follow me, Retreat, Advance, Fall back, formations, fire and weapon orders). Up: missions. Down: weapon mode |
| SELECT + Circle on the world map | Bring the camera back to your party (it follows the party again) |
| Circle twice quickly on the world map | Keep waiting without holding Circle: time keeps flowing until you press any button |
| Cross on a save (Load Game) | Load it. Square selects a save without loading it, for Delete |
| Triangle on a party screen (after a battle, garrison, hiring) | Moves the whole stack of the selected troop. Cross moves one |
| Triangle on the loot side of a loot screen | Takes all the loot into your inventory until it is full. On your own items Triangle equips as before |
| Hold L + R at launch | Repair the installation |

The game's Options > Controls screen shows the layout with Vita buttons.

**Quitting:** the main menu has no Quit. Save first, then press the PS button and close the game
on its LiveArea screen.

**Front touch screen** (Options, on by default): menus, dialogues, inventory and the world map,
plus tapping Talk / Use / Open prompts and tapping to continue in dialogues. In battles and in
scenes where you walk around, touch does not move your character or turn the camera: use the
sticks for that.

### L2/R2 grip support (rear touch)

For grips that add L2/R2 triggers by pressing the Vita's rear touch panel. Off by default: the rear
panel does nothing. To turn it on, create an empty file named `reartouch` in `ux0:data/warband/`
(in VitaShell: Triangle, New, New file) and start the game. Delete the file to turn it off again.

When it is on, in battle only, a touch on the **upper-left** of the rear panel works like
SELECT + L (next shield) and a touch on the **upper-right** like SELECT + R (next weapon). One
touch is one switch: a finger resting on the panel does not repeat. The lower half and the far
left and right edges of the panel are ignored, so holding the Vita normally does not switch
anything. Outside battle (menus, the world map) the rear panel does nothing.

### Options added by the port

Four rows of the game's Options screen are reused by the port:

| Option | Default | What it does |
|---|---|---|
| **High Quality Textures** | Off | Sharper equipment, trees, shields, grass and sky. Uses about 7 MB more graphics memory, so towns can slow down late in a long session. Takes effect at the next start. |
| **Front Touch Screen** | On | Turns the front touch screen on or off. |
| **Cheats** | Off | Turns on the SELECT cheat buttons below. |
| **Türkçe (Turkish)** | Off | Switches the game to Turkish. |

The rows they replace (damage, shot difficulty, experience and casualty reports) are on by
default. To turn one of these reports off, or back on:

1. Close the game.
2. In VitaShell, open `ux0:data/warband/rgl_config.txt` (VitaShell has a text editor).
3. Find the line and change the number: `1` = on, `0` = off.

   | Report | Line |
   |---|---|
   | Damage | `verbose_damage = 1` |
   | Shot difficulty | `verbose_shot_difficulty = 1` |
   | Experience | `verbose_experience = 1` |
   | Casualties | `verbose_casualties = 1` |

4. Save the file and start the game.

### Cheats

Cheats are **off by default**. Turn on Options > **Cheats**, then hold **SELECT** and press:

| Button | World map | Battle | Inventory / character / party screens |
|---|---|---|---|
| Square | | Heal yourself, then your horse | Inventory: +1000 denars. Character: +1000 XP. Party: +210 XP to the selected troop |
| Triangle | Show all parties (on/off) | Knock out all enemies | Character: next level |
| Circle | | All enemies flee | Character: +50 to all weapon proficiencies |
| Right | | Knock out one enemy | |
| Left | | Slow motion (on/off) | |
| Cross | Teleport the party: pan the camera to empty ground, then SELECT + Cross | | |

On the world map and in battle, a short message at the bottom left confirms the cheat.

### Performance and tips

The port targets **30 fps**. Measured on a PS Vita 1000 during development:

| Scene | Frame rate |
|---|---|
| Campaign, world map, towns | about 30 fps |
| Custom Battle, 25 vs 25 | 30 fps |
| Custom Battle, 39 vs 39 | 22-24 fps |
| Custom Battle, 53 vs 53 | 16-18 fps |

The Custom Battle numbers are from the Farmhouse scene. Other scenes can differ.

- **Battle size:** in Custom Battle, set **Army Size to 40 per side** (about 80 troops). That
  stays playable. Bigger battles work but the frame rate drops.
- Loading: a field battle takes about 3 s, a town centre about 7 s, a castle siege about 9 s.
- Character shadows switch on by themselves in smaller battles on open ground (up to about 80
  soldiers and horses), a few seconds after the start once the frame rate is steady. They stay off
  in towns, castles, sieges and bigger battles, and switch off if memory or the frame rate runs low.
  To keep them on everywhere, edit `ux0:data/warband/rgl_config.txt` while the game is closed: `enable_character_shadows = 1` and
  `character_shadow_detail = 0.05`. They cost 2-3 fps in big battles. Do not raise
  `shadowmap_quality`. To keep them off everywhere, create an empty file named `noshadowauto` in
  `ux0:data/warband/`.
- Edit `rgl_config.txt` only while the game is closed. If the file is missing, the default one is
  copied at the next start.

### FAQ

- **The game does not start.** Check kubridge first: the bythos14 release under `*KERNEL`, and a
  reboot after you added it (see [What you need](#what-you-need)). If it still does not start, try
  with your other plugins turned off.
- **Can I put the game data on uma0: or imc0:?** No. The game reads its data only from
  `ux0:data/warband/`. If you use an SD2Vita, it has to be mounted as ux0:.
- **Does it work on a PS TV?** It has not been tested. All controls are on the physical buttons,
  so the touch screen is not needed.
- **Do I need to overclock?** No. The game sets its own CPU clock (444 MHz).
- **Sleep mode:** sleep and resume were tested briefly on a Vita that also runs the rePatch
  plugin. If the game has problems after sleep on a Vita without rePatch, the
  [FdFix](https://github.com/TheOfficialFloW/FdFix) plugin may help: other so-loader ports
  recommend it. Their instructions also say not to use FdFix together with rePatch. FdFix has not
  been tested with this port.

### Known issues

- The first start takes about 5 to 6 minutes (installation with shader preparation, then about 1
  minute until the main menu). Once only.
- Music that is not converted yet is silent.
- Only the Native module runs. Large mods do not fit in the Vita's memory.
- No multiplayer.
- Only version 1.071 of the Android game works.
- The damage, shot difficulty, experience and casualty report rows are not in Options (see
  [Options added by the port](#options-added-by-the-port) to change them).
- Big battles (about 50 per side and more) run at a lower frame rate.
- The whole campaign has not been played from start to finish on the Vita.
- With the front touch screen on, a tap on a save in Load Game loads it. To delete a save, select it
  with Square first.

### Checking your files

If the installer refuses a file, compare it with this table. The APK is checked by the installer
itself. On a PC, `certutil -hashfile FILE MD5` (Windows), `md5sum FILE` (Linux) or `md5 FILE`
(macOS) shows the MD5 of a file.

| File | Size | MD5 |
|---|---|---|
| the APK (any name ending in `.apk`) | about 8 MB | checked by the installer |
| `main.40.com.taleworlds.mbwarband.obb` | 743,735,352 bytes | `f6559817b01b54a2b5eaa0099da2a184` |
| `patch.60.com.taleworlds.mbwarband.obb` | 89,301,048 bytes | `6588afa12d2db40b0a4d6ecc8a204567` |

- Other versions do not work, and neither do the PC version's files.
- APKs with a modified engine (for example ARM64 bridge repackages) are refused.
- The zip may have any name and any folder inside. An encrypted, incompletely downloaded or damaged
  zip is refused: unzip it on a PC and copy the two `.obb` files instead.
- Copy the APK and the zip themselves into `ux0:data/warband/install/`. An APK or a zip inside
  another folder is not found.

### Installer messages

When something is missing, the installer stops on one of these screens. After you fix the problem,
**Cross** tries again. **Circle** quits. If you have to quit the game to fix it (for example to
copy files with VitaShell), start the game again afterwards: the installer checks again.

- "APK not found" or "OBB files not found": copy your files into `ux0:data/warband/install/` (see
  [Installation](#installation)). If the two `.obb` files were deleted from `ux0:data/warband/`
  after the installation, the installer looks for them again at the next start: copy them (or the
  zip) into `ux0:data/warband/install/` again.
- "This APK is modified", "Wrong APK version", "The APK is damaged" or "OBB file not usable": the
  file is not the original 1.071 file, or the copy is incomplete. See
  [Checking your files](#checking-your-files).
- "libshacccg.suprx is not installed": see [What you need](#what-you-need).
- "Not enough free space": the screen shows how much space is needed and how much is free on ux0:.
  Free some space, then press Cross.
- "Battery low": connect the charger and the installer continues by itself, or press Cross to
  continue anyway.
- "VPK files missing": install `warband.vpk` again.
- "Installation failed": press Cross to try again. If it fails again, report it with `log.txt` (see
  [Reporting issues](#reporting-issues)).

### Reporting issues

Report problems on the [Issues](https://github.com/ShadowKingPSV/warband-vita/issues) page. The
issue form asks for the same things. Please include:

- The port version, your Vita model and firmware. The version is in the `[build]` line of
  `log.txt` (`version 01.01` means v1.0.1).
- Your plugins: the list in `ur0:tai/config.txt` (or `ux0:tai/config.txt` if your Vita uses that
  one).
- Battle size and any changes you made to `rgl_config.txt`.
- The steps that lead to the problem.
- **The log:** the game writes a short log to `ux0:data/warband/log.txt` on its own. The log of
  the run before is kept as `log_prev.txt` in the same folder. Attach both: after a crash and a
  relaunch, the crash is in `log_prev.txt`. To turn the log off, create an empty file `log_off` in
  that folder.
- After a crash: the newest `ux0:data/psp2core-*.psp2dmp` crash dump, if there is one. Put it in a
  .zip first: GitHub does not accept that file type.
- A screenshot, if it shows the problem.

Do not attach game files or personal information.

### Building from source (developers only)

Players do not need this: download `warband.vpk` from [Releases](../../releases).

You need Linux (or WSL) and a **softfp** build of VitaSDK (the Android engine uses the softfp float
ABI). A standard hardfp VitaSDK does not work. [BUILDING.md](BUILDING.md) has the full steps: the
SDK, the libraries, vitaGL with the port's patch, the installer metadata and the build commands.

### Credits

- **TaleWorlds Entertainment**: Mount & Blade: Warband and its engine. The game, its data and its
  trademarks belong to TaleWorlds.
- **[TheFloW](https://github.com/TheOfficialFloW) (Andy Nguyen)**: the so-loader approach
  (gtasa_vita), the original so_util, kubridge.
- **[bythos14](https://github.com/bythos14)**: the kubridge version used by the port.
- **[Rinnegatamante](https://github.com/Rinnegatamante)**: vitaGL, so_util extensions, so-loader
  work.
- **[Volodymyr Atamanenko (v-atamanenko)](https://github.com/v-atamanenko)**: the so-loader
  template, FalsoJNI, FalsoNDK. **Ellie J Turner**: FalsoNDK.
- **Firelight Technologies**: FMOD Ex (`libfmodex.so`, taken from your APK).
- **VitaSDK** team and the vdpm package authors.
- **Vita3K** team: the emulator was used during development.
- Research references (studied, no code taken):
  [WarbandRecomp](https://github.com/fallout666222/WarbandRecomp),
  [arm64-bridge-mnbw](https://github.com/phys-winner/arm64-bridge-mnbw) and
  [MNBTool](https://github.com/remixer-dec/MNBTool).
- **FFmpeg**: the installer's audio converter follows FFmpeg's resampler and IMA ADPCM arithmetic
  (LGPL 2.1 or later).

**Contributors**

- **[RobloxPro1453](https://github.com/RobloxPro1453)**: release build performance cleanup (#1).
- **[u/imtru9989](https://www.reddit.com/user/imtru9989/)**: battle frame rate measurements with and without shadows, which led to the automatic shadow fix.
- **DejaVu fonts**: the installer font.
- The libraries built into the port: zlib, libogg, libvorbis, Opus, libFLAC, libsndfile, mpg123,
  LAME, vitaShaRK, OpenSL ES for PS Vita and math-neon (see `THIRD_PARTY.md`).

Licenses: `LICENSE` (MIT, the port) and `THIRD_PARTY.md` (everything else).

### Disclaimer

This is an unofficial fan-made project and is not affiliated with or endorsed by TaleWorlds
Entertainment, NVIDIA or Sony Interactive Entertainment.

Mount & Blade: Warband and all related game content belong to their respective rights holders.
This project provides only the porting code and tools needed to use a legally obtained copy of
the game. The original game binaries, assets, music and other copyrighted game content are not
part of the distribution.

Third-party components keep their own licenses. See `LICENSE`, `LICENSES/` and `THIRD_PARTY.md`.

### A Personal Note from the Developer

As a longtime Mount & Blade: Warband fan, a passionate console enthusiast, and someone who grew up with the culture of online gaming forums, I am genuinely proud to bring this wonderful game to the PS Vita community.

As a Turkish gamer, I would especially like to thank TaleWorlds Entertainment for creating such an extraordinary game that has touched the lives of millions of players around the world.

My sincere thanks also go to Rinnegatamante, TheOfficialFloW, and the countless other developers who have kept the PS Vita alive, shared their knowledge and work, and made projects like this possible.

I am a self-taught technology and console enthusiast rather than a professional software developer. Like many projects developed today, this project also benefited from AI-assisted development tools. I believe in being transparent about their use.

This is not a commercial endeavor. It is a passion project born out of my love for Warband, the PS Vita, and the gaming community I have been a part of for many years.

I hope you enjoy playing it as much as I enjoyed bringing it to life.

See you in Calradia!

— ShadowKing

---

## Türkçe

İçindekiler: [Gereksinimler](#gereksinimler) | [Kurulum](#kurulum) | [Kontroller](#kontroller) |
[Sık sorulan sorular](#sık-sorulan-sorular) | [Bilinen sorunlar](#bilinen-sorunlar) |
[Hata bildirimi](#hata-bildirimi) | [Derleme](BUILDING.md) | [Sürüm notları](CHANGELOG.md)

**Mount & Blade: Warband**'ın PlayStation Vita için geliştirilen gayriresmî native portu. Oyunun Android / NVIDIA SHIELD için yayımlanan 1.071 sürümünü (`com.taleworlds.mbwarband`) temel alıyor.

Oyunun orijinal ARMv7 motoru (`libMBExpMobile.so`), so-loader aracılığıyla doğrudan PS Vita üzerinde çalışıyor. Android'e özgü sistem çağrıları Vita'ya uyarlandı, grafik işlemleri için vitaGL kullanıldı. Ayrıca oyunun Vita'nın donanımına uygun şekilde çalışabilmesi için çeşitli optimizasyonlar yapıldı. Herhangi bir emülasyon veya streaming söz konusu değil.

**ShadowKing** tarafından yapay zekâ destekli geliştirme araçlarından da yararlanılarak hazırlanan, tamamen hobi amaçlı bir proje. Port ücretsizdir ve bağış kabul edilmemektedir.

> [!IMPORTANT]
> Bu proje oyunun orijinal çalıştırılabilir dosyalarını, kütüphanelerini, grafiklerini, seslerini veya diğer oyun verilerini içermez. Kurulum için oyunun desteklenen Android sürümüne ait, yasal yollarla edindiğiniz kendi oyun dosyalarınızı kullanmanız gerekiyor.

VPK paketi yalnızca portun kodunu, otomatik kurulum sistemini, Vita tuş görsellerini ve bir yazı tipini içeriyor. Oyunun kendisi size ait APK ve OBB dosyalarından kuruluyor.

- Tek oyunculu senaryo (Native modülü), kayıt alma, kayıt yükleme, otomatik kayıt, Özel Savaş (Custom Battle) ve eğitim modu mevcut. Multiplayer desteği yok.
- Türkçe ve İngilizce dil desteği mevcut. Her iki dil de gerçek PS Vita üzerinde test edildi.
- Projenin TaleWorlds Entertainment ile resmî bir bağlantısı bulunmuyor.

### Ekran görüntüleri

Aşağıdaki ekran görüntülerinin tamamı PS Vita 1000 modelinde alındı.

| | |
|:---:|:---:|
| ![Ana menü](screenshots/main-menu.png)<br>Ana menü | ![Meydan savaşı](screenshots/field-battle.png)<br>Meydan savaşı |
| ![Köyde savaş](screenshots/village-battle.png)<br>Köyde savaş | ![Karda gün batımı](screenshots/snow-sunset.png)<br>Savaştan sonra karda gün batımı |
| ![Lord ile diyalog](screenshots/lord-dialogue.png)<br>Lord ile diyalog | ![Kontrol ayarları](screenshots/controls.png)<br>PS Vita'ya özel kontrol şeması |
| ![Şehir sokakları](screenshots/town-street.png)<br>Şehir sokakları | ![Dünya haritası](screenshots/world-map.png)<br>Dünya haritası: Dhirim |
| ![Calradia haritası](screenshots/calradia-map.png)<br>Calradia, uzaktan | ![Custom Battle kurulumu](screenshots/custom-battle-setup.png)<br>Custom Battle kurulumu |
| ![Yüz editörü](screenshots/face-editor.png)<br>Karakter oluşturma: yüz editörü | ![Sancak seçimi](screenshots/banner.png)<br>Sancak seçimi |
| ![Köy menüsü](screenshots/village-menu.png)<br>Köy menüsü | ![Savaş sonucu](screenshots/battle-result.png)<br>Savaş sonucu |

### Gereksinimler

- **HENkaku ve VitaShell yüklü bir PS Vita.** Port, 3.60 firmware ve HENkaku Enso kurulu bir PS Vita 1000 (OLED) üzerinde test edildi. Diğer modeller ve firmware sürümleri henüz test edilmedi.
- **bythos14 tarafından geliştirilen kubridge eklentisinin v0.3.1_hotfix veya daha yeni bir sürümü.** [Buradan indirebilirsiniz.](https://github.com/bythos14/kubridge/releases) TheFloW'un eski kubridge v0.1 sürümü, portun ihtiyaç duyduğu `kuKernelMemProtect` fonksiyonunu içermediği için çalışmıyor. `kubridge.skprx` dosyasını `ur0:tai/` klasörüne kopyalayın ve taiHEN yapılandırma dosyanızdaki mevcut `*KERNEL` satırının altına aşağıdaki satırı ekleyin (ikinci bir `*KERNEL` satırı eklemeyin). `ux0:tai/config.txt` dosyası varsa taiHEN `ur0:tai/config.txt` dosyasını okumaz ve düzenlemeniz gereken dosya odur. Yoksa `ur0:tai/config.txt` dosyasını düzenleyin. Dosyayı VitaShell ile düzenleyebilirsiniz:

  ```
  *KERNEL
  ur0:tai/kubridge.skprx
  ```

  Ardından Vita'yı yeniden başlatın. Eklenti kurulu değilse veya kurulumdan sonra cihazı yeniden başlatmadıysanız oyun açılmaz ve kurulumdan sonra "Error: kubridge.skprx is not installed." hatası verir.
- **libshacccg.suprx:** Dosyanın `ur0:data/` veya `ur0:data/external/` klasöründe bulunması gerekiyor. Oyun, shader derleme işlemleri için bu dosyayı kullanıyor. Cihazınızda yoksa [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D/releases/latest) uygulamasıyla kurabilirsiniz: VPK'sını VitaShell ile kurun ve Vita internete bağlıyken bir kez çalıştırın. Aksi hâlde oyun açılışta "libshacccg.suprx kurulu değil" (libshacccg.suprx is not installed) hatası verir.
- **Mount & Blade: Warband Android 1.071 oyun dosyaları:** Oyunun size ait kopyasından aşağıdaki üç dosyaya ihtiyacınız var:
  - **APK:** Yaklaşık 8 MB boyutunda bir `.apk` dosyası. Dosyanın adı önemli değil.
  - **OBB:** `main.40.com.taleworlds.mbwarband.obb` ve `patch.60.com.taleworlds.mbwarband.obb` isimli iki oyun veri dosyası. Bunlar genellikle `com.taleworlds.mbwarband` adlı bir klasörün veya ZIP arşivinin içinde bulunur. Oyun Android cihazınızda kuruluysa OBB dosyalarına `Android/obb/com.taleworlds.mbwarband/` konumundan ulaşabilirsiniz.

  Oyun kendi Android cihazınızda kuruluysa bir APK extractor uygulamasıyla APK dosyasını çıkarabilir, ardından APK ve OBB dosyalarını USB üzerinden bilgisayarınıza aktarabilirsiniz.

  OBB dosyaları ZIP arşivinin içindeyse arşivi açmadan Vita'ya kopyalayabilirsiniz. Yalnızca Android 1.071 sürümü destekleniyor (bkz. [Oyun dosyalarını doğrulama](#oyun-dosyalarını-doğrulama)). Ana menüde gördüğünüz "v1.158" ibaresi, Android 1.071 paketindeki oyun motorunun sürümüdür; farklı bir oyun sürümü kurduğunuz anlamına gelmez.
- **Boş depolama alanı:** `ux0:` üzerinde toplam yaklaşık 1,3 GB boş alan gerekiyor. OBB dosyalarını ZIP olarak aktarırsanız kurulum sırasında geçici olarak yaklaşık 513 MB ek alana ihtiyaç duyulur. Kurulum sistemi başlamadan önce boş alanı kontrol eder ve işlem tamamlandığında ZIP dosyasını silme seçeneği sunar.
- **Şarj cihazı:** İlk kurulumu Vita şarja takılıyken yapmanız önerilir. Pil seviyesi düşükse ve cihaz şarj olmuyorsa kurulum ekranında uyarı gösterilir.

### Kurulum

Önce kubridge ve libshacccg.suprx'i hazırlayın (bkz. Gereksinimler). Bundan sonra kurulum için VitaShell yeterli. Bilgisayarda herhangi bir dönüştürme işlemi yapmanıza veya klasörleri tek tek hazırlamanıza gerek yok.

1. **VPK dosyasını kurun.** [Releases](../../releases) sayfasından `warband.vpk` dosyasını indirin, Vita'ya aktarın ve VitaShell üzerinden kurun. VitaShell paketin "genişletilmiş izinler" (extended permissions) istediğini söyleyip devam edilsin mi diye sorabilir: Evet deyin. Bu uyarı bu port için normal. Warband simgesi Vita'nın ana ekranına eklenecek.
2. **Oyunu ilk kez çalıştırın.** Oyun otomatik olarak `ux0:data/warband/install/` klasörünü oluşturacak ve "APK bulunamadı" (APK not found) ekranını gösterecek. **Daire** tuşuna basarak çıkın. İsterseniz bu klasörü VitaShell üzerinden kendiniz oluşturup bu adımı atlayabilirsiniz.
3. **Oyun dosyalarını Vita'ya aktarın.** APK dosyasını ve OBB dosyalarını (ZIP arşivi, `com.taleworlds.mbwarband` klasörü veya iki ayrı `.obb` dosyası olarak) VitaShell'in FTP ya da USB bağlantısını kullanarak `ux0:data/warband/install/` klasörüne kopyalayın. APK'nın uzantısının `.apk`, ZIP arşivinin uzantısının `.zip` olması yeterli. Kurulum sistemi dosyaları içeriklerine göre tanır.
4. **Oyunu yeniden çalıştırın.** Vita'yı şarja takın ve otomatik kurulumun tamamlanmasını bekleyin. Kurulum ekranında hangi işlemin yapıldığını, ilerleme durumunu ve kalan süreyi görebilirsiniz. Shader hazırlığı da bu aşamada yapılır. Bu işlem yaklaşık **4-5 dakika** sürer ve yalnızca ilk kurulumda yapılır. OBB dosyalarını ZIP arşivi olarak aktardıysanız arşivin açılması yaklaşık 4 dakika daha sürer ve yaklaşık 513 MB daha boş alan gerekir. İsterseniz ZIP'i önceden bilgisayarda açıp iki OBB dosyasını ayrı ayrı aktararak bu süreyi kısaltabilirsiniz.
5. **Kurulum dosyalarını silmek isteyip istemediğinizi seçin.** Kurulum tamamlandığında APK dosyasını (ve varsa ZIP arşivini) silmek isteyip istemediğiniz sorulur. **Çarpı** ile silebilir, **Daire** ile saklayabilirsiniz. Kurulumdan sonra oyunun bu dosyalara ihtiyacı kalmaz.
6. **İlk açılışın tamamlanmasını bekleyin.** Oyun ilk açılışta model önbelleğini hafıza kartına oluşturur. Ana menüye ulaşması yaklaşık 1 dakika sürer. Sonraki açılışlarda bu süre yaklaşık 30 saniyeye düşer.

| | |
|:---:|:---:|
| ![Oyun dosyaları hazırlanıyor](screenshots/install-files.png)<br>4. adım: oyun dosyalarının hazırlanması | ![Müzik ve shader işlemleri](screenshots/install-music-shaders.png)<br>4. adım: müzik ve shader dosyalarının hazırlanması |
| ![Dosyaları silme onayı](screenshots/install-delete-question.png)<br>5. adım: kurulum dosyalarını silme onayı | |

**Kurulumla ilgili önemli notlar:**

- Müzik ve shader dosyaları kurulumun son aşamasında hazırlanır. Beklemek istemezseniz **Daire** tuşuyla bu aşamayı atlayıp oyuna girebilirsiniz. Henüz dönüştürülmemiş müzikler çalmaz; dönüştürme işlemi bir sonraki açılışta kaldığı yerden devam eder. Atladığınız shader işlemlerini oyun açılırken kendisi yapacağı için açılış birkaç dakika daha uzun sürebilir.
- Kurulum herhangi bir nedenle yarıda kesilirse oyunu yeniden çalıştırmanız yeterli. İşlem kaldığı yerden devam eder.
- Oyun dosyalarını doğrudan `ux0:data/warband/` klasörüne de aktarabilirsiniz. Kurulum sistemi her iki klasörü de kontrol eder.
- **`ux0:data/warband/` klasöründeki iki OBB dosyasını silmeyin.** Kurulum sistemi dosyaları buraya taşır veya ZIP arşivinden buraya çıkarır. Oyun çalışırken bu dosyaları kullanmaya devam eder.
- **Kurulumu onarma:** Oyunu açarken **L + R** tuşlarını kurulum ekranı görünene kadar basılı tutun. Kurulum sırasında dönüştürülen dosyalar kontrol edilir ve bozuk olanlar yeniden oluşturulur. Onarım başlamazsa `ux0:data/warband/` klasöründe `install_repair` adında boş bir dosya oluşturup (VitaShell'de: Üçgen, Yeni, Yeni dosya) oyunu çalıştırın. Onarım bittikten sonra bu dosyayı silin; aksi hâlde oyun her açılışta onarım işlemini başlatır.
- Oyun kayıtlarınız `ux0:data/warband/Savegames/Native/` klasöründe tutulur.

### ux0:data/warband klasör yapısı

- `install/`: Kurulum için APK ve OBB dosyalarını aktardığınız klasör.
- `main.40.com.taleworlds.mbwarband.obb` ve `patch.60.com.taleworlds.mbwarband.obb`: Orijinal oyun verileri. Bu dosyaları silmeyin.
- Kurulum sisteminin oluşturduğu diğer dosya ve klasörler: Vita için dönüştürülmüş oyun verileri.
- `Savegames/Native/`: Oyun kayıtlarınız.
- `rgl_config.txt`: Oyun ayarları.
- `log.txt` ve `log_prev.txt`: Oyunun son iki çalıştırılmasına ait log dosyaları.
- İsteğe bağlı olarak oluşturabileceğiniz boş dosyalar: `log_off` (log tutmayı devre dışı bırakır), `noshadowauto` (karakter gölgelerinin otomatik açılmasını engeller), `reartouch` (arka dokunmatikle silah değiştirme, aşağıya bakın) ve `install_repair` (her açılışta kurulumu onarır).

### Güncelleme ve kaldırma

- **Güncelleme:** Yeni `warband.vpk` dosyasını VitaShell üzerinden mevcut sürümün üzerine kurmanız yeterli. `ux0:data/warband/` klasöründeki oyun verileriniz ve kayıtlarınız korunur. Sürüm bazında yapılan değişiklikleri [CHANGELOG.md](CHANGELOG.md) dosyasından (İngilizce) takip edebilirsiniz.
- **Kaldırma:** Oyunu Vita'nın ana ekranından diğer uygulamalarda olduğu gibi kaldırabilirsiniz. Bu işlem `ux0:data/warband/` klasöründeki verileri silmez. Depolama alanını tamamen geri kazanmak istiyorsanız bu klasörü VitaShell üzerinden ayrıca silin. **Bu işlem oyun kayıtlarınızı da siler.** Kayıtlarınızı saklamak istiyorsanız önceden `ux0:data/warband/Savegames/` klasörünü yedekleyin.

### Kontroller

Oyunu tamamen PS Vita'nın fiziksel tuşlarıyla oynayabilirsiniz. Ekranda sanal tuş bulunmuyor.

| PS Vita | İşlev |
|---|---|
| Sol analog | Hareket. Dünya haritasında kamerayı hareket ettirir (harita imleci ekranın ortasında kalır). |
| Sağ analog | Kamerayı kontrol eder. "Control Attack Direction" seçeneği açıksa saldırı yönünü de belirler. |
| Çarpı / Daire / Kare / Üçgen | Orijinal gamepad'deki A / B / X / Y tuşlarının karşılığı. Üçgen: konuşma / etkileşim. Dünya haritasında beklemek için Daire'yi basılı tutun. |
| Menülerde L / R | Paneller ve sekmeler arasında geçiş. |
| Diğer durumlarda L / R | Savaş sırasında savunma / saldırı. |
| START | Menü. |
| SELECT (kısa basış) | Geri dönme, bulunduğunuz yerden ayrılma veya geri çekilme. |
| SELECT + L / SELECT + R | Bir sonraki kalkana / silaha geçme. |
| SELECT + Aşağı | Birinci şahıs kamera açısına geçme. |
| SELECT + Yukarı | Yakınlaştırma (zoom). |
| Savaşta D-pad | Sol: birlik gruplarını seç. Sağ: birlik komutları (Charge, Hold this position, Follow me, Retreat, Advance, Fall back, dizilişler, ateş ve silah emirleri). Yukarı: görevler. Aşağı: silah modu. |
| Dünya haritasında SELECT + Daire | Kamerayı tekrar birliğinize odaklar ve birliğinizi takip etmeye başlar. |
| Dünya haritasında Daire'ye hızlıca iki kez basmak | Daire'yi basılı tutmadan beklemeye devam eder. Herhangi bir tuşa basana kadar zaman akar. |
| Kayıt yükleme ekranında Çarpı | Seçili kaydı yükler. Kaydı silmek için yüklemeden seçmek istediğinizde Kare tuşunu kullanın. |
| Birlik ekranında Üçgen (savaş sonrası, garnizon, asker kiralama) | Seçili askerin tamamını tek seferde taşır. Çarpı tek tek taşır. |
| Ganimet ekranında, imleç ganimet tarafındayken Üçgen | Envanter dolana kadar bütün ganimeti alır. Kendi eşyalarının üzerindeyken Üçgen eskisi gibi kuşanır. |
| Oyun açılırken L + R (basılı tutun) | Kurulumu onarır. |

Oyunun Seçenekler > Kontroller (Controls) ekranında PS Vita için hazırlanan kontrol şemasını görebilirsiniz.

**Oyundan çıkmak için:** Ana menüde Çıkış (Quit) seçeneği bulunmuyor. Oyununuzu kaydettikten sonra PS tuşuna basın ve oyunu LiveArea üzerinden kapatın.

**Ön dokunmatik ekran:** Seçenekler menüsünden açılıp kapatılabilir ve varsayılan olarak açıktır. Menülerde, diyaloglarda, envanterde ve dünya haritasında dokunmatiği kullanabilir, Konuş / Kullan / Aç seçeneklerine dokunarak etkileşime girebilir ve diyaloglarda ekrana dokunarak ilerleyebilirsiniz. Savaşta ve karakterinizle dolaştığınız sahnelerde dokunmatik karakteri yürütmez, kamerayı da çevirmez. Bunun için analog çubukları kullanın.

### L2/R2 kılıf desteği (arka dokunmatik)

Arka dokunmatik panele basarak L2/R2 tetiği ekleyen kılıflar için. Varsayılan olarak kapalı, arka panel hiçbir şey yapmaz. Açmak için `ux0:data/warband/` klasöründe `reartouch` adında boş bir dosya oluşturun (VitaShell'de: Üçgen, Yeni, Yeni dosya) ve oyunu başlatın. Kapatmak için dosyayı silmeniz yeterli.

Açıkken, yalnızca savaşta, arka panelin **sol üst** kısmına dokunmak SELECT + L (sonraki kalkan), **sağ üst** kısmına dokunmak SELECT + R (sonraki silah) ile aynı işi görür. Her dokunuş bir kez değiştirir. Parmağınız panelde durursa tekrar etmez. Panelin alt yarısı ile en sol ve en sağ kenarları dikkate alınmaz, yani Vita'yı normal tutarken yanlışlıkla silah değişmez. Savaş dışında (menüler, dünya haritası) arka panel hiçbir şey yapmaz.

### Porta özel oyun ayarları

Oyunun Seçenekler menüsündeki dört mevcut ayar, PS Vita portuna özel aşağıdaki seçenekler için kullanıldı:

| Seçenek | Varsayılan | Açıklama |
|---|---|---|
| **Yüksek Kalite Doku** | Kapalı | Teçhizat, ağaçlar, kalkanlar, çimenler ve gökyüzünde daha net dokular sağlar. Yaklaşık 7 MB ek grafik belleği kullanır, bu yüzden uzun bir oturumun sonunda kasabalarda yavaşlama olabilir. Değişiklik bir sonraki açılışta uygulanır. |
| **Ön Dokunmatik Ekran** | Açık | Ön dokunmatik ekran desteğini açar veya kapatır. |
| **Hileler** | Kapalı | Aşağıdaki SELECT tuş kombinasyonlarıyla hile kullanımını etkinleştirir. |
| **Türkçe** | Kapalı | Oyunun dilini Türkçe yapar. |

Bu seçeneklerin yerine geçtiği orijinal hasar, atış zorluğu, deneyim ve kayıp bildirimleri varsayılan olarak açık. Bu bildirimleri kapatmak veya tekrar açmak için:

1. Oyunu kapatın.
2. VitaShell'in metin düzenleyicisiyle `ux0:data/warband/rgl_config.txt` dosyasını açın.
3. İlgili satırı bulun ve değeri değiştirin: `1` açık, `0` kapalı.

   | Bildirim | Ayar |
   |---|---|
   | Hasar | `verbose_damage = 1` |
   | Atış zorluğu | `verbose_shot_difficulty = 1` |
   | Deneyim | `verbose_experience = 1` |
   | Kayıplar | `verbose_casualties = 1` |

4. Dosyayı kaydedin ve oyunu yeniden açın.

### Hileler

Hileler **varsayılan olarak kapalıdır**. Kullanmak için Seçenekler > **Hileler** ayarını açın. Ardından **SELECT** tuşunu basılı tutarak aşağıdaki tuşlardan birine basın:

| Tuş | Dünya haritası | Savaş | Envanter / karakter / birlik ekranı |
|---|---|---|---|
| Kare | | Önce kendi canınızı, ardından atınızın canını yeniler. | Envanter: +1000 dinar. Karakter: +1000 XP. Birlik: seçili askere +210 XP. |
| Üçgen | Haritadaki tüm birlikleri gösterir veya gizler. | Tüm düşmanları bayıltır. | Karakter: bir sonraki seviyeye geçer. |
| Daire | | Tüm düşmanlar kaçmaya başlar. | Karakter: tüm silah becerilerine +50. |
| Sağ | | Bir düşmanı bayıltır. | |
| Sol | | Ağır çekimi açar veya kapatır. | |
| Çarpı | Birliğinizi haritada ışınlar. Kamerayı boş bir araziye getirin ve SELECT + Çarpı'ya basın. | | |

Dünya haritasında veya savaşta bir hile kullandığınızda sol altta kısa bir bilgi mesajı görüntülenir.

### Performans ve önerilen ayarlar

Portun hedefi **30 FPS**. Aşağıdaki değerler geliştirme sırasında gerçek bir PS Vita 1000 üzerinde ölçüldü:

| Senaryo | Performans |
|---|---|
| Tek oyunculu senaryo, dünya haritası ve şehirler | Yaklaşık 30 FPS |
| Özel Savaş (Custom Battle), 25 vs 25 | 30 FPS |
| Özel Savaş (Custom Battle), 39 vs 39 | 22-24 FPS |
| Özel Savaş (Custom Battle), 53 vs 53 | 16-18 FPS |

Özel Savaş testleri Farmhouse haritasında yapıldı. Performans diğer haritalarda farklılık gösterebilir.

- **Savaş büyüklüğü:** Özel Savaş modunda **Army Size ayarını her iki taraf için 40** olarak ayarlamanızı öneririm (toplam yaklaşık 80 asker). Bu ölçekte savaşlar oynanabilir seviyede kalıyor. Daha kalabalık savaşlar da mümkün ancak FPS düşüyor.
- **Yükleme süreleri:** Meydan savaşı yaklaşık 3 saniye, şehir merkezi yaklaşık 7 saniye, kale kuşatması yaklaşık 9 saniye.
- **Karakter gölgeleri:** Açık arazideki küçük savaşlarda (asker ve at sayısı toplam yaklaşık 80'e kadar) FPS istikrarlı hâle geldiğinde, savaş başladıktan birkaç saniye sonra karakter gölgeleri otomatik olarak açılır. Şehirlerde, kalelerde, kuşatmalarda ve büyük savaşlarda kapalı kalır. Boş bellek azaldığında veya FPS düştüğünde de otomatik olarak kapatılır. Gölgelerin her yerde açık kalmasını istiyorsanız oyun kapalıyken `ux0:data/warband/rgl_config.txt` dosyasındaki `enable_character_shadows = 1` ve `character_shadow_detail = 0.05` ayarlarını kullanın. Bu ayar büyük savaşlarda performansı 2-3 FPS düşürür. `shadowmap_quality` değerini yükseltmeyin. Otomatik karakter gölgelerini tamamen devre dışı bırakmak için `ux0:data/warband/` klasöründe `noshadowauto` adında boş bir dosya oluşturun.
- `rgl_config.txt` dosyasında yalnızca oyun kapalıyken değişiklik yapın. Dosya silinirse bir sonraki açılışta varsayılan ayar dosyası yeniden oluşturulur.

### Sık sorulan sorular

- **Oyun açılmıyor, ne yapmalıyım?** Öncelikle kubridge eklentisini kontrol edin. bythos14 sürümünü kullandığınızdan, taiHEN ayar dosyasındaki `*KERNEL` bölümüne doğru satırı eklediğinizden ve cihazı yeniden başlattığınızdan emin olun (bkz. [Gereksinimler](#gereksinimler)). Sorun devam ederse diğer eklentilerinizi geçici olarak devre dışı bırakıp tekrar deneyin.
- **Oyun dosyalarını `uma0:` veya `imc0:` üzerinde tutabilir miyim?** Hayır. Oyun verileri yalnızca `ux0:data/warband/` konumundan okunuyor. SD2Vita kullanıyorsanız cihazınızda `ux0:` olarak tanımlanmış olmalı.
- **PS TV'de çalışıyor mu?** Henüz test edilmedi. Ancak tüm kontroller fiziksel tuşlara atandığı için dokunmatik ekran zorunlu değil.
- **Overclock yapmam gerekiyor mu?** Hayır. Oyun CPU frekansını otomatik olarak 444 MHz'e ayarlıyor.
- **Uyku moduyla ilgili bir sorun var mı?** Uyku modu ve oyuna geri dönme, rePatch eklentisinin de kurulu olduğu bir Vita'da kısa süreli olarak test edildi. rePatch kurulu olmayan bir cihazda uyku modundan çıkınca sorun yaşarsanız [FdFix](https://github.com/TheOfficialFloW/FdFix) eklentisi yardımcı olabilir. FdFix, diğer so-loader portlarında da öneriliyor ancak kendi dokümantasyonunda rePatch ile birlikte kullanılmaması gerektiği belirtiliyor. FdFix bu portla henüz test edilmedi.

### Bilinen sorunlar

- Kurulum ve shader hazırlığı dahil ilk açılış yaklaşık 5-6 dakika sürer (kurulumun ardından ana menüye ulaşmak yaklaşık 1 dakika). Bu işlem yalnızca bir kez yapılır.
- Dönüştürülmesi henüz tamamlanmamış müzik parçaları çalmaz.
- Şu an yalnızca orijinal Native modülü çalışıyor. Büyük modlar Vita'nın bellek kapasitesini aşıyor.
- Multiplayer desteği bulunmuyor.
- Yalnızca oyunun Android 1.071 sürümü destekleniyor.
- Hasar, atış zorluğu, deneyim ve kayıp bildirimlerine ilişkin ayarlar Seçenekler menüsünde yer almıyor. Bunları değiştirmek için [Porta özel oyun ayarları](#porta-özel-oyun-ayarları) bölümüne bakın.
- Büyük savaşlarda (taraf başına yaklaşık 50 asker ve üzeri) FPS düşüyor.
- Tek oyunculu senaryo henüz Vita üzerinde baştan sona oynanarak test edilmedi.
- Ön dokunmatik ekran açıkken kayıt yükleme menüsünde bir kayda dokunursanız oyun o kaydı doğrudan yükler. Kayıt silmek istiyorsanız önce Kare tuşuyla seçin.

### Oyun dosyalarını doğrulama

Kurulum sistemi oyun dosyalarınızı kabul etmiyorsa aşağıdaki boyut ve MD5 değerlerini kontrol edin. APK doğrulaması kurulum sistemi tarafından otomatik olarak yapılır.

| Dosya | Boyut | MD5 |
|---|---|---|
| APK (uzantısı `.apk` olan dosya) | Yaklaşık 8 MB | Otomatik doğrulanır |
| `main.40.com.taleworlds.mbwarband.obb` | 743.735.352 bayt | `f6559817b01b54a2b5eaa0099da2a184` |
| `patch.60.com.taleworlds.mbwarband.obb` | 89.301.048 bayt | `6588afa12d2db40b0a4d6ecc8a204567` |

- Diğer Android sürümleri ve PC sürümüne ait oyun dosyaları desteklenmiyor.
- Oyun motoru değiştirilmiş APK dosyaları (örneğin ARM64 bridge kullanılarak yeniden paketlenen sürümler) kabul edilmez.
- ZIP arşivinin adı veya içindeki klasör yapısı önemli değil. Ancak şifreli, eksik indirilmiş veya bozuk ZIP dosyaları kabul edilmez. Bu durumda arşivi bilgisayarınızda açıp iki OBB dosyasını ayrı ayrı aktarın.
- ZIP dosyasını doğrudan kurulum klasörüne kopyalayın. Başka bir alt klasör içine koyarsanız kurulum sistemi arşivi bulamaz.

### Kurulum sırasında karşılaşabileceğiniz mesajlar

Kurulumda eksik veya hatalı bir dosya tespit edilirse aşağıdaki ekranlardan biri gösterilir. Sorunu giderdikten sonra **Çarpı** tuşuyla yeniden deneyebilir veya **Daire** tuşuyla çıkabilirsiniz. Vita'nızın sistem dili Türkçe değilse bu mesajlar İngilizce gösterilir.

- **"APK bulunamadı" (APK not found) / "OBB dosyaları bulunamadı" (OBB files not found):** Oyun dosyalarınızı `ux0:data/warband/install/` klasörüne aktarın (bkz. [Kurulum](#kurulum)). Kurulumdan sonra `ux0:data/warband/` içindeki iki OBB dosyasını sildiyseniz oyun sonraki açılışta bunları tekrar arar. OBB dosyalarını veya ZIP arşivini yeniden `ux0:data/warband/install/` klasörüne kopyalayın.
- **"Bu APK değiştirilmiş" (This APK is modified) / "APK sürümü yanlış" (Wrong APK version) / "APK bozuk" (The APK is damaged) / "OBB dosyası kullanılamıyor" (OBB file not usable):** Dosya orijinal 1.071 sürümüne ait olmayabilir veya aktarım sırasında eksik kopyalanmış olabilir. [Oyun dosyalarını doğrulama](#oyun-dosyalarını-doğrulama) bölümüne bakın.
- **"libshacccg.suprx kurulu değil" (libshacccg.suprx is not installed):** [Gereksinimler](#gereksinimler) bölümündeki kurulum adımlarını uygulayın.
- **"Yeterli boş yer yok" (Not enough free space):** Ekranda `ux0:` üzerinde gereken ve mevcut boş alan gösterilir. Yeterli alanı açtıktan sonra Çarpı'ya basın.
- **"Pil zayıf" (Battery low):** Vita'yı şarja taktığınızda kurulum otomatik olarak devam eder. Dilerseniz Çarpı'ya basarak da devam edebilirsiniz.
- **"VPK dosyaları eksik" (VPK files missing):** `warband.vpk` dosyasını VitaShell üzerinden yeniden kurun.
- **"Kurulum başarısız" (Installation failed):** Çarpı tuşuyla yeniden deneyin. Sorun devam ederse `log.txt` dosyasını ekleyerek hata bildiriminde bulunun (bkz. [Hata bildirimi](#hata-bildirimi)).

### Hata bildirimi

Karşılaştığınız sorunları GitHub'daki [Issues](https://github.com/ShadowKingPSV/warband-vita/issues) bölümünden bildirebilirsiniz. Türkçe hata bildirimi de yapabilirsiniz. Bildirim formunda aşağıdaki bilgiler isteniyor:

- Kullandığınız port sürümü, PS Vita modeli ve firmware sürümü. Port sürümünü `log.txt` dosyasındaki `[build]` satırından öğrenebilirsiniz (`version 01.01`, v1.0.1 anlamına gelir).
- Cihazınızda kurulu eklentiler (`ur0:tai/config.txt` veya cihazınızın kullandığı `ux0:tai/config.txt` dosyasındaki liste).
- Savaş büyüklüğü ve `rgl_config.txt` dosyasında yaptığınız değişiklikler.
- Sorunla karşılaşmadan önce oyunda ne yaptığınız ve sorunu tekrar oluşturmak için izlenmesi gereken adımlar.
- **Log dosyaları:** Oyun otomatik olarak `ux0:data/warband/log.txt` dosyasına log kaydı oluşturur. Bir önceki çalıştırmaya ait log ise aynı klasörde `log_prev.txt` olarak saklanır. Hata bildiriminize iki dosyayı da ekleyin. Oyun çöktükten sonra yeniden açtıysanız çökmeye ait log `log_prev.txt` dosyasında yer alır. Log tutmayı kapatmak için aynı klasörde `log_off` adında boş bir dosya oluşturabilirsiniz.
- **Crash dump:** Oyun çöktüyse ve oluşmuşsa `ux0:data/psp2core-*.psp2dmp` dosyalarından en güncel olanını ekleyin. GitHub bu dosya türünü doğrudan kabul etmediği için önce ZIP olarak sıkıştırın.
- Sorunu gösteren bir ekran görüntüsü (varsa).

Lütfen hata bildirimlerinize orijinal oyun dosyalarını veya kişisel bilgilerinizi eklemeyin.

### Kaynak koddan derleme (geliştiriciler için)

Oyunu oynamak için kaynak kodu derlemenize gerek yok. [Releases](../../releases) sayfasından `warband.vpk` dosyasını indirip kurmanız yeterli.

Kaynak kodu derlemek için Linux (veya WSL) ve VitaSDK'nın **softfp** sürümü gerekiyor. Android oyun motoru softfp floating-point ABI kullandığı için standart hardfp VitaSDK ile derleme yapılamıyor. SDK kurulumu, gerekli kütüphaneler, porta özel vitaGL yaması, kurulum sisteminin metadata dosyaları ve derleme komutları [BUILDING.md](BUILDING.md) dosyasında (İngilizce) ayrıntılı olarak anlatılıyor.

### Emeği geçenler

- **TaleWorlds Entertainment:** Mount & Blade: Warband ve oyun motorunun geliştiricisi. Oyun, oyun verileri ve ilgili markalar TaleWorlds'e aittir.
- **[TheFloW](https://github.com/TheOfficialFloW) (Andy Nguyen):** so-loader yaklaşımı (gtasa_vita), orijinal so_util ve kubridge.
- **[bythos14](https://github.com/bythos14):** Portta kullanılan kubridge sürümü.
- **[Rinnegatamante](https://github.com/Rinnegatamante):** vitaGL, so_util geliştirmeleri ve so-loader çalışmaları.
- **[Volodymyr Atamanenko (v-atamanenko)](https://github.com/v-atamanenko):** so-loader şablonu, FalsoJNI ve FalsoNDK. **Ellie J Turner:** FalsoNDK.
- **Firelight Technologies:** FMOD Ex (`libfmodex.so`, kendi APK dosyanızdan alınır).
- **VitaSDK** ekibi ve vdpm paketlerini hazırlayan geliştiriciler.
- **Vita3K** ekibi: Geliştirme sırasında kullanılan PS Vita emülatörü.
- Teknik referans olarak incelenen, ancak kod kullanılmayan projeler: [WarbandRecomp](https://github.com/fallout666222/WarbandRecomp), [arm64-bridge-mnbw](https://github.com/phys-winner/arm64-bridge-mnbw) ve [MNBTool](https://github.com/remixer-dec/MNBTool).
- **FFmpeg:** Kurulum sisteminin ses dönüştürücüsünde FFmpeg'in yeniden örnekleme (resampling) ve IMA ADPCM hesaplama yöntemleri esas alındı (LGPL 2.1 veya üzeri).

**Katkıda bulunanlar**

- **[RobloxPro1453](https://github.com/RobloxPro1453):** Yayın sürümünde performans temizliği (#1).
- **[u/imtru9989](https://www.reddit.com/user/imtru9989/):** Savaşta gölgeli ve gölgesiz FPS ölçümleri. Otomatik gölge düzeltmesi bu ölçümlerle yapıldı.
- **DejaVu fonts:** Kurulum ekranında kullanılan yazı tipi.
- Porta dahil edilen kütüphaneler: zlib, libogg, libvorbis, Opus, libFLAC, libsndfile, mpg123, LAME, vitaShaRK, OpenSL ES for PS Vita ve math-neon (bkz. `THIRD_PARTY.md`).

Portun MIT lisansı `LICENSE` dosyasında, üçüncü taraf bileşenlerin lisans bilgileri ise `THIRD_PARTY.md` dosyasında yer alıyor.

### Yasal bilgilendirme

Bu proje bağımsız bir hayran projesidir. TaleWorlds Entertainment, NVIDIA veya Sony Interactive Entertainment ile resmî bir bağlantısı bulunmadığı gibi bu şirketler tarafından onaylanmış bir proje de değildir.

Mount & Blade: Warband ve oyunla ilgili tüm içerik ilgili hak sahiplerine aittir. Proje yalnızca yasal yollarla edinilmiş bir oyun kopyasının PS Vita üzerinde çalıştırılması için gereken port kodunu ve araçları sunar. Oyunun orijinal çalıştırılabilir dosyaları, oyun verileri, müzikleri ve diğer telif hakkıyla korunan içerikleri dağıtım paketine dahil edilmemiştir.

Üçüncü taraf bileşenler kendi lisans koşullarına tabidir. Ayrıntılar için `LICENSE`, `LICENSES/` ve `THIRD_PARTY.md` dosyalarına bakabilirsiniz.

### Geliştiriciden bir not

Uzun yıllardır Mount & Blade: Warband oynayan, konsollara meraklı ve eski oyun forumlarının kültürüyle büyümüş biri olarak en sevdiğim oyunlardan birini PS Vita'ya kazandırabilmek benim için gerçekten çok özel.

Bir Türk oyuncu olarak, ülkemizden çıkıp dünyanın dört bir yanında milyonlarca oyuncuya ulaşan böyle bir oyun için başta TaleWorlds Entertainment olmak üzere emeği geçen herkese teşekkür etmek istiyorum.

Ayrıca PS Vita'yı yıllardır ayakta tutan, bilgi ve birikimlerini toplulukla paylaşan Rinnegatamante, TheOfficialFloW ve diğer tüm homebrew geliştiricilerine de teşekkür ederim. Onların çalışmaları olmasaydı bu projeyi hayata geçirmek mümkün olmazdı.

Profesyonel bir yazılım geliştiricisi değilim. Kendi kendine öğrenen, teknolojiye ve konsollara meraklı biriyim. Geliştirme sürecinde yapay zekâ destekli araçlardan da faydalandım ve bu konuda şeffaf olmayı önemsiyorum.

Bu projeyi herhangi bir ticari beklenti, bağış veya ödül amacıyla değil; Warband'a, PS Vita'ya ve yıllardır bir parçası olduğum oyun topluluğuna duyduğum sevgiyle geliştirdim.

Umarım siz de oynarken benim bu projeyi geliştirirken aldığım kadar keyif alırsınız.

Calradia'da görüşmek üzere!

**ShadowKing**
