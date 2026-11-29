# iOS → PS Vita port template

A loader that runs 32-bit iOS games (ARMv6/ARMv7 Mach-O, OpenGL ES 1.1) natively on the PS Vita, with
an Objective-C runtime and the UIKit / Foundation / CoreAudio / MediaPlayer pieces those games use.
It grew out of the *Ridge Racer Accelerated* port, which runs at full speed on real hardware, and keeps
everything that is not specific to one game.

**Read [TEMPLATE.md](TEMPLATE.md) before starting a port**: steps, tools and the lessons learned.

## Quick start

```sh
cp -r ~/templates/template_para_ios_project ~/my_port && cd ~/my_port
git init
python3 -I tools/prepare_from_ipa.py "My Game.ipa"     # data folder + values for CMakeLists.txt
# edit the "per-port settings" block of CMakeLists.txt and the slug in .psvita-toolkit.json
cmake -S . -B build && cmake --build build -j8          # -> build/<name>.vpk
```

## What is included

| Module | Role |
|---|---|
| `macho.c`, `tools/macho_prep.py` | Mach-O loader (fixed address via kubridge, rebase table, imports, symbol hooks) |
| `objc_rt.c`, `asm.S` | Objective-C 2.0 runtime (`objc_msgSend`, classes, categories, selectors) |
| `foundation.c` | NSString, collections, NSNumber, NSBundle, timers, run loop, notifications, CF functions |
| `uikit.c` | UIApplicationMain (MainWindow.nib emulation), UIView/UIWindow, touches (+ virtual cursor), accelerometer, alerts (system dialog + loader-drawn menu), MPMoviePlayer, app lifecycle (PS button / sleep) |
| `gles.c` | OpenGL ES 1.1 over vitaGL: drawable FBO, render scale, screen modes, multitexture emulation, OES paletted textures, performance log |
| `audio.c` | OpenAL mixer, AudioQueue, AudioFile / ExtAudioFile, CAF reader, IMA4 decoder, AAC through sceAudiodec |
| `movie.c` | Movies with sceAvPlayer (H.264 + AAC) |
| `cgraphics.c` | Software CoreGraphics: CGBitmapContext (RGBA/gray/alpha), CTM + state stack, clipping, antialiased paths, CGImage (PNG/CgBI), gradients, CGFont text (FreeType), UIGraphics image contexts (per thread), UIImage |
| `text.c` | UIKit string drawing (`drawInRect:withFont:`...) with FreeType, into the current CG context |
| `foundation_ext.inc`, `darwin_ext.inc` | Binary plists, NSData/NSDate/NSFileManager/NSUserDefaults/..., CF functions; libc, softfp math, zlib, Darwin ctype, old libstdc++ ABI |
| `cxx.c` | C++ runtime pieces and the SjLj exception unwinder |
| `darwin.c` | Darwin libc / pthreads / sockets emulation |
| `patch.c` | **The only game-specific file**: hooks, input mapping, per-frame logic |

## Credits

- **[MetalSyntax](https://github.com/MetalSyntax)** — [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate),
  the base of this template (Mach-O loader, Darwin libc emulation, AudioSession, CgBI decoder, tools).
  Support the author: [ko-fi.com/metalsyntax](https://ko-fi.com/metalsyntax).
- **[Rinnegatamante](https://github.com/Rinnegatamante)** — [vitaGL](https://github.com/Rinnegatamante/vitaGL)
  (LGPL-3.0, `vendor/vitaGL/COPYING.LESSER`) and [soloader-boilerplate](https://github.com/Rinnegatamante/soloader-boilerplate).

> ios-loader-boilerplate has no license file: ask its author before publishing a port based on it.
> Never commit game files; every user needs their own legally obtained, decrypted copy.
