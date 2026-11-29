# NBA JAM HD — PS Vita port

Unofficial PS Vita port of **NBA JAM by EA SPORTS** (iOS version 1.1.71, 2014-15 rosters). The original ARMv7 iOS
executable runs natively on the console through a Mach-O loader that implements the parts of iOS the game uses
(Objective-C, UIKit, Foundation, GLKit, OpenGL ES 2 on top of vitaGL, audio, libc++...).

**The Mach-O loader is based on [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate)
by [MetalSyntax](https://github.com/MetalSyntax).** If you enjoy this port, please support his work:
[Ko-fi](https://ko-fi.com/metalsyntax) · [PayPal](https://paypal.me/MetalSyntax).

> **This repository does not contain any game files.** You need your own legally obtained, decrypted copy of the
> NBA JAM 1.1.71 IPA (armv7 slice). NBA JAM, EA SPORTS and NBA are trademarks of their respective owners; this
> project is not affiliated with or endorsed by Electronic Arts or the NBA.

<p align="center"><a href="#installation">Installation</a> · <a href="#controls">Controls</a> ·
<a href="#known-issues">Known issues</a> · <a href="#credits">Credits</a></p>

## Disclaimer

This project contains no original game code, executables or assets. It only includes the loader and its own
patches. To play you need your own legal copy of the game; no game files are or will be distributed.

## Screenshots

<img src="screenshot/2026-11-29-015036.jpg" width="480">
<img src="screenshot/2026-11-29-015044.jpg" width="480">
<img src="screenshot/2026-11-29-015205.jpg" width="480">
<img src="screenshot/2026-11-29-015216.jpg" width="480">
<img src="screenshot/2026-11-29-015449.jpg" width="480">

## Status

- Matches at ~58-60 fps on the console; audio, menus and controls fully working.
- Physical Vita controls (the game's own gamepad scheme, the same as the Android version).
- 2014-15 rosters, 245 players.
- Also runs on the [Vita3K](https://vita3k.org/) emulator (see below).

## Requirements

- PS Vita / PS TV with HENkaku or h-encore + Ensō (firmware 3.60 / 3.65 recommended).
- [kubridge](https://github.com/TheOfficialFloW/kubridge) (`ur0:tai/kubridge.skprx` under `*KERNEL`).
- `libshacccg.suprx`, extracted with [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D).
- Optional: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (`*KERNEL`): when installed, the port runs its
  background threads on the 4th CPU core as well.
- Your decrypted NBA JAM 1.1.71 IPA. Only that version works: the SHA-1 of the executable
  `Payload/NBAJam.app/NBAJam` must be `d0820f5bad09a14b7453d6ef6bc7d2ceb662fa4e`.

## Installation

1. Prepare the data folder from your IPA (Python 3):
   ```sh
   python3 -I tools/prepare_from_ipa.py "NBA_JAM_1.1.71.ipa"
   ```
   This creates `ux0_data/nbajamhd/` (including `res/audio.pak`, which avoids hitches when sounds load).
2. Copy `ux0_data/nbajamhd/` to `ux0:data/nbajamhd/` on the Vita (VitaShell USB/FTP, or
   `python3 -I tools/deploy_data.py --ip <vita ip>`).
3. Install the `.vpk` (from [Releases](../../releases), or build it as described below).
4. The first load is slow: shaders are compiled the first time and cached afterwards.

## Controls

In a match:

| Button | Action |
|---|---|
| Left stick / D-pad | Move |
| ✕ | Pass |
| □ | Shoot (hold to jump, release to shoot / block) |
| ○ | Steal / shove (with the ball: spin move) |
| △ | Special |
| R | Turbo |
| L | Elbow (the game's second turbo button) |
| L + R | Assisted alley-oop (pass, then shoot) |
| Right stick | Shoot (flick up to jump, release to shoot) |
| START | Pause |

Manual alley-oop: without the ball, run to the rim and press shoot.

In menus:

| Input | Action |
|---|---|
| D-pad / left stick | Move |
| ✕ | Accept |
| ○ | Back |
| START | Back / pause |

On the team / player selection screen you can also use the **touch screen**, move between teams with **L / R** or
the analog stick, and press **✕** to confirm.

Everything can be remapped in `ux0:data/nbajamhd/config.txt` (`shoot=square`, `turbo=r`, combos with `+`...),
along with `resolution` (1.0-2.0), `screen` (fill / original) and `core3` (auto / off).

## Vita3K

The game also runs on Vita3K. Install the `.vpk`, copy the data folder to `<Vita3K>/ux0/data/nbajamhd/`, and set
the game's custom config (right click → Configure) to the **OpenGL** backend renderer. The CapUnlocker 4th-core
option is not available on the emulator (the port detects it and carries on normally).

## Building

Requires [VitaSDK](https://vitasdk.org/) (with vitashark, mathneon, freetype, libpng, zlib, bzip2 and kubridge).

```sh
cmake -S . -B build
cmake --build build -j8          # -> build/nbajamhd.vpk
```

vitaGL is included in `vendor/vitaGL` (with local changes, see `vendor/vitaGL/VENDORED.md`) and is built
automatically.

## Known issues

- The first load of the menus and of the first match is slow (shader compilation).
- The pause menu runs at about 43 fps (matches run at 58-60).
- Online / multiplayer features, the store and EA services do not work.

## How it works

- `source/patch.c`: everything specific to NBA JAM (hooks by address, controls, PNG cache...).
- The rest of `source/` is the generic iOS → Vita loader; see [TEMPLATE.md](TEMPLATE.md) (steps, tools and lessons
  learned) and [TEMPLATE_README.md](TEMPLATE_README.md) (modules).
- `tools/`: data preparation, packing of large directories, crash dump analysis, LiveArea.

Notable performance work: precise GLKit frame pacing, block and small-file caches, `audio.pak` with background
prefetch of sound effects and music, a cache of decoded PNGs, and background threads kept off the game's core
(and on the 4th core with CapUnlocker).

## Credits

- **[MetalSyntax](https://github.com/MetalSyntax)**, author of the Mach-O loader
  [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate) ("iOS Mach-O Loader Boilerplate
  for PS Vita"), the foundation of this port: Mach-O loading, Darwin libc / pthreads emulation, AudioSession, the
  CgBI decoder and tools. His boilerplate builds on the Inotia2-vita architecture and is the iOS counterpart of
  soloader-boilerplate. Support the author: [Ko-fi](https://ko-fi.com/metalsyntax) ·
  [PayPal](https://paypal.me/MetalSyntax).
- **[Rinnegatamante](https://github.com/Rinnegatamante)**: [vitaGL](https://github.com/Rinnegatamante/vitaGL)
  (LGPL-3.0, `vendor/vitaGL/COPYING.LESSER`), [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK),
  [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D) and
  [soloader-boilerplate](https://github.com/Rinnegatamante/soloader-boilerplate).
- **[TheFloW](https://github.com/TheOfficialFloW)**: [kubridge](https://github.com/TheOfficialFloW/kubridge) and
  HENkaku.
- **[GrapheneCt](https://github.com/GrapheneCt)**: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)
  (optional, 4th core).
- **[elliencode](https://github.com/elliencode)**: [nba-jam-psv](https://github.com/elliencode/nba-jam-psv), the
  port of the Android version (4.00.80), used as a reference: gamepad scheme, function matching against the
  Android symbols, and fixes for the same engine. And those he credits: TheFloW (.so loader) and
  [gl33ntwine](https://github.com/v-atamanenko) (SoLoBoP).
- **[VitaSDK](https://vitasdk.org/)** and its libraries: FreeType, libpng, zlib, bzip2,
  [math-neon](https://github.com/andrepuschmann/math-neon).
- **SQLite** (public domain, `vendor/sqlite`) and the **Cephes** math library by Stephen L. Moshier (fast sine /
  cosine).
- **Electronic Arts / Bight Games**: NBA JAM. The game and its assets belong to their owners.
- Port: **[gmejia11](https://github.com/gmejia11)**, with help from Claude (Anthropic).

## Licenses

- vitaGL: LGPL-3.0 (source code included in `vendor/vitaGL`).
- ios-loader-boilerplate has no license file: its use here depends on its author's (MetalSyntax) permission.
- Never commit game files (IPA, `ux0_data/`, extracted assets) to this repository.
