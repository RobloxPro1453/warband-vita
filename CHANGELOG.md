# Changelog

## v1.0.1

Install the new `warband.vpk` over v1.0 with VitaShell. Your game data and saves stay.

- Optional L2/R2 grip support: with an empty `reartouch` file in `ux0:data/warband/`, a touch on the upper-left / upper-right of the rear panel in battle switches to the next shield / next weapon (like SELECT + L / R). Off by default.
- Party screens (after a battle, garrison, hiring): L/R into the middle column now lands on the action button (Take, Give, Hire...) instead of Done.
- Party screens: select a troop and press Triangle to move the whole stack at once (like Ctrl+click on PC). Party size, prisoner limits and hiring costs still apply.
- Loot screens (after a battle, chests): with the cursor on the loot side, Triangle takes everything into your inventory until it is full. On your own items Triangle still equips. Not on merchant screens.
- Fixed a crash on the Character screen after using the level cheat many times: the cheat now stops at level 62 (past level 63 the game ran off its level table).
- Automatic character shadows now also turn off when short frame rate dips keep coming, not only after 5 s of low fps in a row. Thanks to u/imtru9989 for the measurements.
- Credits screen shows the port version and the contributors.
- Release builds no longer run the test builds' performance counters and timers on every frame. Thanks to [RobloxPro1453](https://github.com/RobloxPro1453) (#1).

## v1.0

First public release. An unofficial native PS Vita port of Mount & Blade: Warband, based on the
Android version 1.071. Single player only. You need your own copy of the game: the release contains
no game files. Download: [Releases](https://github.com/ShadowKingPSV/warband-vita/releases).

### What works

- Campaign (Native) with saving, loading and autosaves, Custom Battle, tutorial.
- Field battles, sieges, towns, castles and villages.
- English and Turkish (Options > Türkçe).
- Options added by the port: High Quality Textures (off by default), Front Touch Screen (on by
  default), Cheats (off by default, SELECT button combinations).
- A cheat used on the world map or in battle shows a short message in the game's message line
  (bottom left).
- All controls on the physical buttons. SELECT + Circle on the world map brings the camera back to
  your party. Hold Circle on the world map to wait, or press it twice quickly to keep waiting
  until the next button press. In Load Game, Cross on a save loads it.
- The double-Circle wait on the world map no longer stops during the game's slow weekly trade and
  price updates.
- Long encounters with many battle waves in a row no longer drop to a few frames per second when
  graphics memory runs low.
- Late in a long session, the town or castle menu after walking the streets is drawn in full: the
  streets' memory is now freed when the menu opens, not only on the world map.
- In battles and in scenes where you walk around, the front touch screen no longer moves your
  character or turns the camera (the Android version's invisible touch sticks); the sticks do that.
  Before, a tap on a village menu option could leave the character walking on by itself.
  Tapping Talk / Use / Open prompts still works.
- In long sessions (for example Training and Custom Battle before the campaign), bodies of soldiers
  no longer stay invisible for the rest of a battle when graphics memory runs low. Meshes that were
  not drawn since the last scene give their graphics memory back, and a mesh that found no memory is
  tried again when there is room.
- An installer on the first start that checks the APK and the OBB data and prepares the game files
  on the memory card.

### Known issues

- The first start takes about 5 to 6 minutes (installation with shader preparation, then about 1
  minute until the main menu). This happens once; later starts take about 30 seconds.
- Music that is not converted yet is silent. It is converted at the next start.
- Only the Native module runs. No multiplayer.
- The damage, shot difficulty, experience and casualty report rows are not in Options. The README
  shows how to change them in `rgl_config.txt`.
- Big battles (about 50 per side and more) run at a lower frame rate.
- If graphics memory runs out (a long session, a long chain of battle waves, a crowded town centre
  late in a campaign), a few objects (for example the leaves of some trees) may be missing until
  memory frees up or the scene ends.
- The whole campaign has not been played from start to finish on the Vita.
- With the front touch screen on, a tap on a save in Load Game loads it. To delete a save, select it
  with Square first.
