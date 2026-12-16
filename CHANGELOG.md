# Changelog

## Unreleased

## 0.15.5 - 2026-12-16

- Fixed character outlines and shadows drawing in front of faces and bodies in the native renderer.

## 0.15.4 - 2026-12-07

- Fixed a freeze/crash after long sessions or cutscenes caused by EE callback stacks overflowing into the game heap (including when loading existing save states).

## 0.15.3 - 2026-12-06

- Fixed distant buildings and background scenery showing through walls in the native renderer.

## 0.15.2 - 2026-12-06

- Fixed some enemies and composite objects turning invisible in the native renderer.

## 0.15.1 - 2026-12-06

- Fixed doubled/ghosted images during in-engine cutscenes in the native renderer.

## 0.15.0 - 2026-12-06

- Added automatic save states on a dedicated load-only Auto-save slot (every 2 minutes by default, with configurable toggle, interval, and notification style in F1 > Saves).

## 0.14.2 - 2026-11-28

- Fixed a long-session IOP memory leak that could freeze the game when starting a cinematic.
- Fixed the objective star not showing on the full map.

## 0.14.1 - 2026-11-27

- With "Skip spell animations" on, combat effects and sounds of spells like Flash Sword load and play normally again.
- With "Item limit 999" on, the colons in the play-time clock display properly instead of `11`.

## 0.14.0 - 2026-11-27

- New Bestiary page in the in-game menu with four tabs:
  - **Monsters** and **Items**: live drop tables read from memory, 2-column grids with smooth marquee scrolling, item icons decoded from the disc, and on-demand 3D thumbnails rendered from monster `.chr` models.
  - **Weapons**: complete per-character main and sub weapon lists with ATK stats, party character face portraits, and Main/Sub type filtering.
  - **Fusion**: full Toady weapon synthesis guide decoded from the disc (`gama_matrix2.cfg.bin`), with filtering by character, Main/Sub type, input weapon, output weapon, and input + output partner lookup.
- Reorganized the in-game menu into a cleaner 2-level sidebar (**Game**, **Settings**, **System**) and renamed the top header to **Menu**.
- Redesigned the Controls diagram to match the official Steam Deck silhouette.
- Fixed Jaster's gun texture visibility and opacity in Remaster/native rendering mode.

## 0.13.0 - 2026-11-26

- New "Remaster mode" (enabled by default): 2x GPU texture upscaling (Anime4K CNN for 3D textures and 2xBR for 2D/UI), mipmaps, 16x anisotropic filtering, half-resolution SSAO, FXAA and contrast-adaptive sharpening (CAS).
- Major Steam Deck performance and power optimizations: direct VU1 outline and shadow-volume builders, SSE/AVX2 skinning and 3D culling, draw call batching, Zen 2 (`-march=znver2`) + ThinLTO builds, and lower idle overhead.
- Cleaned up the Display menu: removed the obsolete "Scaling filter" and "Sharper picture" options.

## 0.12.7 - 2026-11-25

- Steadier 60 fps and lower power draw and heat on the Steam Deck across exploration and battles.

## 0.12.6 - 2026-11-23

- New option "Skip spell animations": the scene of a spell or special move is skipped by itself, with no button to press.

## 0.12.5 - 2026-11-23

- The Achievements page shows the count of a counted achievement (for example 3/9 transporters) while it is under way.
- The scrollbar of the spell list in battle stays in its window when the list is short.

## 0.12.4 - 2026-11-23

- The item limit option now goes up to 999 per item instead of 99.
- New option "Fast travel from the map": with the map open, choose an activated transporter with the d-pad and travel to it.

## 0.12.3 - 2026-11-22

- The RetroAchievements notice no longer shows each time the game starts.
- The notices for an unlocked achievement, the free camera, a full bag and the quick saves are translated in French, German, Spanish and Italian.
- The area name at the bottom of the screen shows whole in French, German, Spanish and Italian (accents are drawn as plain letters); it was cut at the first accent or dash, or missing.
- The glow around a character (the Lightning Sword aura) is a thin white outline again, no longer a wide light smear on the floor.

## 0.12.2 - 2026-11-22

- The backward jump in battle is no longer much higher and farther than it should be at 60 fps.

## 0.12.1 - 2026-11-22

- Importing a PCSX2 save no longer leaves an empty save (the game said it was corrupted) with some memory cards; importing again from the installer repairs it.
- With a European disc installed, the game's text starts in the Deck's language
  (Steam's, else the system's) on a first start, as the installer and the menu
  do; English when that language is not among the five.
- The stone dog monsters are textured (they were grey and see-through).
- Loading a save state no longer freezes or crashes the game, nor breaks the pause menu, with the European texts.

## 0.12.0 - 2026-11-22

- The installer goes page by page (disc, place, extras, achievements, recap), and says the achievements start on when you signed in.
- The installer can import your PCSX2 save of the game: it looks for your memory card by itself (PCSX2, EmuDeck, RetroDECK, SD card), and you can choose a card file or folder by hand when it finds none.
- The logos at boot can be skipped with a button (A, B, X, Y or Start), also at the first launch.
- The loading screen's "Press A" comes up as soon as the game has loaded, not after the whole story text.
- The home screen makes soft sounds: a light tick when the selection moves, a tap when a button is pressed, and a warm chord when Play starts the game.
- A new game starts with the camera rotation on "Reversed"; existing saves keep their own choice.
- No more button combinations: L4 (F1) opens the menu. Developer tools removed.
- Native renderer, lighter on the Deck: steady 60 fps, about 4 W less. Starts at 2x. Texture packs are not drawn for now.
- No "Fullscreen" option or F11: the game is always fullscreen on the Deck.
- Quick loads keep the music, the battles and the textures, also after restarting the game.
- Quick loads made while the battle rewards are shown no longer lose the scenery's textures (take a new quick save: older ones keep the problem).
- Continue loads your last quick save, not the place where you left the game.
- Overwriting a quick save: the question starts on Overwrite, not Cancel.

## 0.11.0 - 2026-11-19

- Continue: the home screen resumes where you left the game.
- Save states: 5 slots, F2 to save, F3 to load (see `docs/SAVESTATES.md`).
- Back buttons set when adding to Steam: L4 menu, L5 pause, R4 save, R5 load.
- Illustrated tips in the installer while the game builds.
- Loading transition after Play.
- Redesigned home screen and settings; the update now sits in "What's new".
- The menu is one centered window, with new Save states, Actions and Help pages.
- Pause is on F5 (was F2).
- The game pauses when its window loses focus (new default).

## 0.10.0 - 2026-11-18

- Installer, home screen and settings in English, French, German, Spanish and
  Italian.

## 0.9.0 - 2026-11-18

- Options button on the home screen.
- Removed the options that mean nothing on the Deck.

## 0.8.0 - 2026-11-18

- The picture is always 16:10, the Deck's screen.

## 0.7.0 - 2026-11-18

- RetroAchievements: the game's 130 achievements are tracked as you play.

## 0.6.0 - 2026-11-18

- The home screen shows "What's new", readable with the controller.

## 0.5.0 - 2026-11-18

- The installer comes as an AppImage: download it and double-click.
- New installer look and a new home screen.
- Adding to Steam also sets the game's pictures.

## 0.4.0 - 2026-11-17

- Installer window: disc image, folder, then it builds the game and adds it to
  Steam.
- Home screen (Play, Update, Quit) with in-game updates.
- First install is faster, and frames reach the screen at an even pace.

## Before 0.4.0

Versions 0.1.0 to 0.3.0 were Windows releases of the upstream project
([victor-takai/rogue-galaxy-recomp](https://github.com/victor-takai/rogue-galaxy-recomp)).
Their notes are in its history, not here.
