# Ridge Racer Accelerated — PS Vita

A loader that runs **your own copy** of *Ridge Racer Accelerated* for iPhone (v1.4.1) on the PS Vita.
This project **does not include any game file**: you need your own legally obtained, decrypted `.ipa`
(FairPlay `cryptid = 0`).

## Console requirements

- PS Vita / PS TV with HENkaku / h-encore / Ensō.
- **kubridge.skprx** in the `*KERNEL` section of `ur0:tai/config.txt` (reboot after adding it).
  Without this plugin the game closes right away, before showing anything.
- **libshacccg.suprx** (installed with *ShaRKBR33D*). If it is missing, the loader shows a clear error.

## Installation

1. **Prepare the data** from your `.ipa` (on a PC, with Python 3):

   ```sh
   python3 -I tools/prepare_from_ipa.py "Ridge Racer Accelerated.ipa"
   ```

   This creates `ux0_data/ridgeracer_ios/` with `Ridge.app/` and `rebase.bin`. Your purchase receipt
   (`iTunesMetadata.plist`) is never copied.

2. **Copy the data** to the console: the contents of `ux0_data/ridgeracer_ios/` →
   `ux0:data/ridgeracer_ios/` (VitaShell over USB, or over FTP with
   `python3 -I tools/deploy_data.py --ip <Vita IP>`).

3. **Install the VPK** (`build/ridge_racer_accelerated.vpk`) with VitaShell.

4. *(Optional, personal use)* LiveArea made from your copy's artwork:
   `python3 -I tools/make_livearea.py ux0_data/ridgeracer_ios/Ridge.app`, then rebuild. The images go to
   `extras/livearea_local/`, which is never committed.

## Controls

**In a race** — the five control types of PSP Ridge Racer (`controls=A` … `E` in `config.txt`, default **A**):

| Action | A (default) | B | C | D | E |
|---|---|---|---|---|---|
| Steer | stick / D-pad | stick / D-pad | stick / D-pad | stick / D-pad | stick / D-pad |
| Accelerate | ✕ | ✕ | ✕ | ○ | R |
| Brake / drift | □ | □ | ○ | ✕ | L |
| Shift up (manual) | △ | R | R | R | △ |
| Shift down (manual) | ○ | L | L | L | ○ |
| Change view | L | △ | △ | △ | □ |
| Nitro | R | ○ | □ | □ | ✕ |
| Pause | START | START | START | START | START |

Recommended control type: **4** (the default for new save data).

**In menus:** D-pad / stick ↑↓ move the arrows, ✕ confirms (red button), ○ / □ / △ go back.
System dialogs (pause, confirmations) are handled with the Vita buttons.
The touch screen keeps working throughout the game.

## Settings (`ux0:data/ridgeracer_ios/config.txt`)

Created with the defaults on first launch:

| Key | Values |
|---|---|
| `screen` | `fill` (whole 960×544, slightly stretched) or `original` (3:2 with side bars) |
| `resolution` | internal render scale, `1.0` (320×480) to `2.0` (640×960, default, supersampled) |
| `palette` | `rgba` (palette textures converted on load) or `native` (GPU palettes) |
| `controls` | `A`, `B`, `C`, `D` or `E` (PSP Ridge Racer control types, see above) |
| `accelerate`, `brake`, `nitro`, `camera`, `shift_up`, `shift_down`, `pause` | optional overrides of single actions; buttons `cross circle square triangle l r start select up down left right none`, combined with `+` (e.g. `accelerate=cross+r`) |

Options added in newer versions are appended to an existing `config.txt` automatically.

## Notes

- Runs at 30 fps, the cap set by the game itself (its race logic advances one step per frame).
- Rendered internally at 640×960 and scaled down (supersampling); the console keeps 30 fps with GPU headroom.
- ✕ / ○ skip the race replay and the opening camera, and start the game from the title screen
  (on the iPhone these need a touch).
- Store, Game Center and online leaderboards don't work (they depend on Apple's servers).
- The in-race pause menu shows Resume / Main Menu / Restart (the system dialog fits only 3 buttons);
  Options is available from the main menu.
- **Known issue (real console only):** distant objects (trees, structures) can show up as black dots until
  you get closer. It doesn't affect gameplay and doesn't happen in Vita3K.
- **Known issue:** the internal course "Short" closes the game (its texture file in the IPA uses a
  different format).
- **Vita3K:** use the **Vulkan** backend. Vita3K's OpenGL backend crashes when the car reflection textures
  are created.

## Troubleshooting

Create an empty file `ux0:data/ridgeracer_ios/debug.txt` and start the game again: the log
(`ux0:data/ridgeracer_ios/logs/log_00N.log`, the last 5 are kept) switches to detailed mode and is written
line by line, so it survives a crash. Delete `debug.txt` to go back to normal mode (debug mode is slow on the
console).

## Credits

- **[MetalSyntax](https://github.com/MetalSyntax)** — author of
  [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate), the foundation of this port:
  the Mach-O loader, the Darwin libc emulation (`darwin.c`), AudioSession support, the CgBI PNG decoder,
  the project layout and its tools (`macho_prep.py`, `deploy_data.py`, …).
  If you like this work, support its author: [ko-fi.com/metalsyntax](https://ko-fi.com/metalsyntax).
- **[Rinnegatamante](https://github.com/Rinnegatamante)** — author of
  [vitaGL](https://github.com/Rinnegatamante/vitaGL) (the OpenGL implementation used for all graphics,
  LGPL-3.0, see `vendor/vitaGL/COPYING.LESSER`) and of
  [soloader-boilerplate](https://github.com/Rinnegatamante/soloader-boilerplate), the Android project that
  ios-loader-boilerplate is modelled on.
- *Ridge Racer Accelerated* © Namco Bandai Games. This project does not include any game file.

> Note: ios-loader-boilerplate has no license file. Before publishing this port, ask its author for
> permission or to add a license.
