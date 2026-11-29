# Porting an iOS game with this template

This guide is the playbook distilled from the *Ridge Racer Accelerated* port (see
`examples/ridge_racer_accelerated/`). Follow the steps, then keep the **lessons learned** section at hand:
almost every one of them cost hours the first time.

## Requirements

- VitaSDK (`$VITASDK`), Python 3 with Pillow (LiveArea tool).
- A **decrypted** IPA (FairPlay `cryptid = 0`), legally obtained.
- Console: HENkaku / Ensō, **kubridge.skprx** (`*KERNEL` in `ur0:tai/config.txt`) and **libshacccg.suprx**
  (ShaRKBR33D). Without kubridge the app closes before showing anything.
- Vita3K for quick iterations: use the **Vulkan** backend.
- `~/vita-parse-core-master` for crash dumps (`tools/parse_core.py`).

## Steps

1. **Copy the template** to a new folder and `git init` it (keep the repo private until the boilerplate's
   author has agreed to its use).
2. **Prepare the data**: `python3 -I tools/prepare_from_ipa.py "Game.ipa"`. It extracts the bundle to
   `ux0_data/<slug>/`, generates `rebase.bin` and prints the `GAME_*` values for `CMakeLists.txt`.
3. **Per-port settings** in `CMakeLists.txt` (`VITA_APP_NAME`, `VITA_TITLEID`, `DATA_PATH`, `GAME_*`) and the
   slug in `.psvita-toolkit.json`. Check the app delegate and GL view class names (`GAME_APP_DELEGATE`,
   `GAME_GL_VIEW`) with `python3 -I tools/annotate_vita.py <executable> --find AppDelegate`.
4. **Read the rebase report** (`ux0_data/rebase_report.txt`) and the list of imports. Missing C imports show
   up in the log at runtime; add them to the right module (or to `patch_imports` in `patch.c`).
5. **First boot in Vita3K**, then read `ux0:data/<slug>/logs/log_00N.log`:
   - `objc: missing -[Class selector]` → implement the method in `foundation.c` / `uikit.c` (host classes),
     or as a category if the class belongs to the game.
   - `objc: creating stub class X` → an iOS class the game references but never really uses (GameKit,
     StoreKit, ...) is fine as a stub; anything it does use needs a host class.
   - `STALL: no frame presented` → the watchdog dumps the last ObjC messages; add game state to
     `patch_debug_state()` (debug mode) to see where the game waits.
6. **Game-specific code** goes only in `patch.c`: hooks with `macho_hook`, globals through `pic_global`,
   input (`patch_touch_buttons`, `patch_accelerometer`, or hooking the game's own input functions).
7. **Test on the console early.** Vita3K is far more tolerant (see below). Every console crash leaves a
   `psp2core-*.psp2dmp`: `python3 -I tools/parse_core.py <dump>` points at the exact source line.
8. **LiveArea**: `python3 -I tools/make_livearea.py ux0_data/<slug>/<Name>.app [--art title.png]` writes
   `extras/livearea_local/` (git-ignored: it is game artwork) and CMake picks it up.

## Debugging toolkit

| Tool | Use |
|---|---|
| `ux0:data/<slug>/debug.txt` | Debug logging (every line flushed, `l_debug` on, GL details). Slow on the console: delete it to play. |
| `PERF:` log line | Every 300 frames: fps, work, GPU wait, idle. Tells CPU-bound from GPU-bound. |
| Stall watchdog | Logs the last ObjC messages when no frame is presented for 3 s. |
| `tools/annotate_vita.py` | Disassembly with symbols, selectors, PIC loads and import names resolved; `--find` lists symbols. |
| `tools/parse_core.py` | Crash dumps from the console. |
| `tools/cgbi_check.py`, `printf_check.py` | Host tests of the CgBI decoder and the Darwin printf. |
| `PROF per frame:` log line | With PERF: game update / draw callback (and the vitaGL draw calls inside it) / present times, GL calls, ObjC messages, GL token traffic (slow locks, yields, state restores). Tells game code from loader overhead. |
| `GL: frame N dt=... \| file io` | Slow frames (> 150 ms) with the file I/O done in them (calls, ms, main thread share) and shaders compiled. |
| `IO slow:` log lines | File operations over 4 ms (op, path, bytes, thread), first 400: finds what a micro-pause loads. |
| `ux0:data/<slug>/count_imports.txt` | Counts calls to every imported function; the PERF summary lists the top 15 per frame. Slows the game a bit: remove after. |
| `ux0:data/<slug>/trace.txt` + `objc_log_all = 1` | Logs every import call and ObjC message with its guest caller (stripped games: finds the last call before a crash). |
| `ux0:data/<slug>/autokeys.txt` | `<frame> <code>` lines: scripted key events (menu / gamepad tests in Vita3K without a pad, see examples/nba_jam_1.1.71). |
| `own_tracking = 1`, `own_report()`, `objc_alloc_report()` | Leak hunting: live guest blocks by caller, ObjC instances by class. |
| `macho_hook*("@0x<addr\|1>", fn)` | Hooks by unslid address (stripped executables). |

A trick that worked well: compile a decoder or parser on the PC (extract the C section into a test file,
run it with `-fsanitize=address`) before trying it on the Vita.

## config.txt (ux0:data/&lt;slug&gt;/config.txt)

Created with defaults on first launch; options added later are appended to old files.

| Key | Values |
|---|---|
| `screen` | `fill` (960×544) or `original` (game aspect, bars) |
| `resolution` | internal render scale `1.0`–`2.0` (2.0 = 640×960 for iPhone games, supersampled) |
| `palette` | `rgba` (OES paletted textures converted on load) or `native` |

Game options (controls, ...) can be read by `patch.c` from the same file (see the Ridge Racer example).

## Lessons learned

**Loader / data**
- **False pointers in `rebase.bin`.** Packed integers that happen to look like addresses inside the image get
  relocated and corrupt data. In Ridge Racer a script table (`u16` pairs = `0x00090000`) stalled the race
  state machine silently. `macho_prep.py` already rejects BSS-interior targets that are unaligned or far
  from a symbol and sparse numeric tables, but when a state machine "never advances", suspect this first.
- **ObjC string sections are never rebased.** `macho_prep.py` used to scan `__objc_methname` / `__objc_methtype` /
  `__objc_classname`; text bytes that looked like addresses were "relocated" and selectors came out corrupted
  (`missing -[EAGLContext initWithAP...]` in NFS Shift 2). Now excluded like `__cstring`.
- **Guest categories** (`__objc_catlist`) are merged into their classes by `objc_rt_attach_categories`, also on
  host classes (e.g. `UIDevice(Hardware) platformClass`). The class registry holds 2048 classes (big EA games
  have more than 500).
- **ARM-mode code.** Some games are built in ARM mode, not Thumb: use `annotate_vita.py <exe> --arm <symbol>`
  (garbage disassembly means the wrong mode). `macho_hook` handles both modes.
- **Apple "crushed" PNGs (CgBI)**: raw deflate, BGRA, premultiplied. `cgbi.c` handles them at runtime;
  `make_livearea.py` has a Python decoder.

**Game logic**
- **Hardcoded GLES 2.** Some armv7 builds ask for GLES 2 unconditionally (e.g. `-[EAGLView getGlesVersionForDevice]`
  returns 2) even though they ship a GLES 1.1 renderer too: hook it to return 1. `EAGLContext initWithAPI:` and
  `initWithAPI:sharegroup:` return nil for API 2.
- **OS / device probes.** Games check the iOS version with `NSClassFromString(@"SomeiOS3Class")` or
  `sysctlbyname("hw.machine")` and quietly lower quality, cap the frame rate or skip features (render
  targets!). Ridge Racer ran at 20 fps with broken car reflections until `Service::isOS30` was hooked.
- **Frame limiters and fixed-step logic.** Many games busy-wait on `CFAbsoluteTimeGetCurrent` to a fixed
  interval and advance their simulation one step per frame. Never unlock above the designed rate (the game
  speeds up); below it, the game runs in slow motion.
- **Touch-only UI.** Map buttons to fixed touch points (`patch_touch_buttons`), or better, hook the game's
  input functions (`GameTouch::isOn`, `NTouch::getTrigger`, ...) so the real controls drive it.

**Threads and runtime** (learned on NFS Shift 2)
- **Guest thread stacks are 2 MB** (`GUEST_THREAD_STACK` in `darwin.c`). iOS gives 512 KB, but host calls use more
  stack than the iOS libraries did. Thread stacks are contiguous: an overflowing thread silently corrupts the top of
  the next one (a sleeping thread "returns" to a garbage PC). If a thread crashes with a random PC right after
  `usleep`/a wait, suspect a neighbour's overflow before anything else.
- **SjLj exceptions are per thread**: list heads and the exception in flight live in a per-thread slot claimed
  atomically (`cxx.c`). A shared slot or a global "current exception" makes a throw in one thread unwind into
  another thread's frames. `eh_unwind` refuses to jump to a stack pointer that is not on the current stack.
- **struct stat** of iOS armv7 is the 64-bit-inode layout even for plain `_stat`/`_fstat`, with 64-bit members
  4-byte aligned: `st_size` is at offset 60 (`darwin_ext.inc`). A wrong layout makes file sizes 0.
- **stdout on secondary threads**: newlib's stdout is not set up there (`puts` jumped to NULL); `puts`/`printf`
  go to the log.
- **Online SDKs** (ads, analytics, stores) are best switched off in `patch.c` (return nil from their init, no-op
  their request functions) rather than emulated.
- `foundation_ext.inc` (binary plists, NSData/NSDate/NSFileManager/NSUserDefaults/locks/NSLocale/NSCharacterSet,
  CFString/CFBundle/CFURL...) and `darwin_ext.inc` (libc, softfp math, zlib, Darwin ctype, old libstdc++ ABI
  forwarded to VitaSDK's libstdc++) cover most of what a 2011-2012 game imports.

**Graphics, text and input** (also from NFS Shift 2)
- **Vita3K renderer**: some ports only show an image with the **OpenGL** backend (set per game in
  `Vita3K/config/config_<TITLEID>.xml`); a black screen with Vulkan is not necessarily a loader bug.
- **Missing GLES 1.1 functions distort the image**: an unresolved `glOrthof`/`glRotatef`/`glScalef` silently does
  nothing and leaves the matrices wrong. `gles.c` now covers them plus fog, `glColor4ub`, `glGetFloatv` and the
  fixed-point (`...x`) variants. Check the `unimpl import: _gl...` lines first when geometry looks wrong.
- **Text as `[] [] []`** means glyph 0: the game's char -> glyph table (an NSDictionary with NSNumber keys) did not
  match. Dictionary keys now compare like Foundation (strings by content, numbers by value, else `isEqual:`).
- **Text from several threads**: FreeType and the glyph caches are serialized by `cg_text_lock()`, and the
  UIGraphics context stack is per thread. Without that, menus built on a loader thread corrupted the heap.
- `free()` from the guest is validated (`d_free_check`): bad pointers are logged with the caller and leaked.
- **Check controller support before investing in a port.** Many iOS games are touch + tilt only (in NFS Shift 2
  even the MIDP `keyPressed` was an empty stub). The virtual cursor (right stick moves it, CROSS = finger) makes
  menus usable, but racing/action controls need per-game `patch_touch_buttons` or input hooks.

**Graphics (vitaGL)**
- **Multitexture is broken in vitaGL's fixed-function path**: enabling texture unit 1 corrupts unit 0.
  `gles.c` splits such draws into two passes (unit 0, then unit 1 blended: `GL_ADD` additive,
  `GL_MODULATE` multiplicative). Known side effect on the console: distant objects can show dark dots.
- **OES paletted textures** (`GL_PALETTE4/8_*`, common in iPhone games) are converted to RGBA on upload;
  the console's GPU palette path showed artifacts.
- **No buffer bound**: GLES ignores `glBufferData` without a bound buffer; vitaGL crashes on the console.
  `gles.c` filters it.

**Audio / video**
- **Decode off the main thread.** Decoding an AudioQueue buffer of AAC on the main thread cost a frame every
  second on the console; `audio.c` decodes on a worker thread.
- **AAC**: `sceAudiodec` takes the raw access units from the CAF (`isAdts = 0`); priming/remainder frames
  from the packet table keep loops gapless.
- **sceAvPlayer** needs CDRAM for its buffers with **kernel-enforced alignment** (its 5 MB work area wants
  1 MB). vitaGL takes almost all CDRAM, so `movie.c` reserves 16 MB before `gles_init` and, when a movie
  starts, allocates one aligned CDRAM block per buffer, mapped with `sceGxmMapMemory`.

**UIKit**
- Call only the delegate methods of the dialog's own class (`alertView:*` vs `actionSheet:*`): games often
  implement both with different button numbering.
- `sceMsgDialog`: at most 3 buttons, no custom-label 2-button mode (2 buttons → native Yes/No), and on the
  console the app gets **no input** while it is open. Alerts with more than 3 buttons use the loader-drawn
  menu in `uikit.c` / `gles.c`.

**Learned on NBA Elite 11 (EA mercury engine, 2026-11)** — all generic, now in the template
- **Mach-O binding**: weak template instantiations (`std::vector::_M_insert_aux`, `std::map`...) are defined in
  the image but reached through the indirect symbol table / external relocations: `macho.c` binds an N_SECT
  symbol to the image like dyld. `macho_hook_orig(name, fn)` hooks an ARM function and returns a thunk that calls
  the original (first two instructions must be PC-independent: check with annotate_vita.py).
- **SQLite**: games link libsqlite3 from iOS. `vendor/sqlite` (amalgamation, SQLITE_OS_OTHER) + `sqlite_vita.c`
  (sceIo VFS, Darwin paths, ":memory:" passed through, softfp doubles, guest destructors).
- **CADisplayLink / NSTimer** (`foundation_ext.inc`, `foundation.c`): frameInterval honoured (NBA = 30 fps).
- **Files**: games keep hundreds of FILEs open (one per asset in an archive); the console caps open files while
  Vita3K doesn't. `darwin.c` virtualises read-only FILEs (LRU pool of 24 real ones). Existence checks are cached
  in `foundation.c` (`file_exists`; ~22,000 stats per NBA match load), emptied on every create/delete/rename.
- **GL state the game reads back must be the game's**: `glGetIntegerv/glGetFloatv(GL_VIEWPORT/GL_SCISSOR_BOX)`
  return the unscaled values the game set. Games save/restore the viewport around render-to-texture; returning
  vitaGL's RS-scaled values left the screen black (console) / frozen (Vita3K) after loading.
- **glCopyTex(Sub)Image2D from the screen**: vitaGL stores FBOs bottom row first but its `glReadPixels` reads
  them top row first, so `copy_from_screen` reads the screen texture memory directly (after a 1-pixel read to
  flush) and box-filters the RS-scaled region down. (Jerseys were black.)
- **OES_mapbuffer**: persistent CPU shadow per buffer, uploaded once before the next draw (games map the same VBO
  hundreds of times while loading).
- **16-bit textures** (4444/5551) always become RGBA8, honouring GL_UNPACK_ALIGNMENT; `glGetError` is hidden
  from the game (some engines abort on any error); `gles_present` restores the game's client array pointers,
  texcoord array, blend and colour (games set pointers once across frames).
- **App lifecycle**: Vita3K reports ON_RESUME on every poll; resume is edge-triggered and filtered (a fake resume
  paused NBA's match loading).
- **Audio**: OpenAL buffer queues (streaming commentary), AudioFileOpenWithCallbacks.
- **Accelerometer from the pad**: left stick X = roll, either stick Y = pitch (read as atan2(z, x)); pitch is
  capped at 80 degrees (at 90 atan2 jumps by 360 and games read the motion backwards).

**Controls for touch-only games** (`uikit.c`, `patch.c`)
- `patch_virtual_touches()`: the port generates touches from the pad each poll (ids kept while held). For
  virtual sticks / gesture buttons placed at runtime, hook their constructor to find them and read their on-screen
  rectangle (example: `examples/nba_elite_11/patch.c`, LayerVStick rect at +0x2F0).
- **D-pad menu focus** (generic, no per-screen tables): `gles.c` records the scissor boxes the game draws its UI
  with (one per button, filtered); the D-pad moves a yellow frame between them, CROSS taps, TRIANGLE taps the
  top-left box (back arrow). The right-stick cursor still works; the last one used owns CROSS.
- Debug: `autopad.txt` ("from to buttons(hex) lx ly rx ry", seconds) scripts the pad like `autotouch.txt` scripts
  touches; `trace_frame.txt` = N (frame N), -1 (first frame copying from the screen), -3 (a 3D frame).

**Vita3K vs. the real console**
| Works in Vita3K | On the console |
|---|---|
| NULL + offset writes (e.g. `AudioQueueReset(NULL)`, vitaGL with no buffer bound) | Data abort |
| `sceMsgDialog` without presenting frames | The dialog never advances (it updates inside `vglSwapBuffers`) |
| Any CDRAM / memory type for sceAvPlayer | Needs aligned CDRAM blocks |
| Backend: NFS Shift 2 crashed with OpenGL (use Vulkan); NBA Elite 11 was black with Vulkan (use OpenGL) | Fine on the console: try both backends in Vita3K (per-game config) |
| Logging every line with open/close | ~20 ms per line: keep normal mode light |
| `glReadPixels` on an FBO returns blank; render-target memory reads as zeros | Works (`gles.c` detects Vita3K this way) |
| FBO scissor box mirrored vertically (`gles.c` pre-mirrors it only on Vita3K) | Correct as is: mirroring hides buttons/text |
| No cap on open files | fopen fails past the cap (virtual FILEs) |
| Stat calls are cheap | Slow on the memory card (existence cache) |

### Lessons from NBA JAM 1.0.55 (EA/Bight engine, examples/nba_jam_1.0.55)

| Symptom | Cause / fix (now in the template) |
|---|---|
| Crash in fclose / garbage FILE after `res/0` | Games fclose twice: closed FILEs go to a dead pool (`VF_DEAD`) instead of being freed |
| PhysFS can't open its zips | Statically linked PhysFS uses POSIX `open/read/lseek/opendir`: `darwin_ext.inc`. iOS armv7 does NOT align 64-bit args: `lseek(fd, lo=r1, hi=r2, whence=r3)` |
| Slow loading | Small POSIX reads on the memory card: 64 KB per-fd read cache (`fdbuf`) |
| Random heap corruption in matches | iOS malloc rounds to 16 bytes and games write past small blocks: `IOS_ROUND` in every malloc/new. Double frees are tolerated (owner table) like iOS |
| `__cxa_guard` races | Thread-safe guards, recursive lock held acquire→release (yields the GL token) |
| GL state corrupted by the loader thread | One thread in vitaGL at a time (GL token, yielded at blocking calls, per-thread buffer/texture bindings) |
| White screen / broken textures | vitaGL fixed-function unit 1 corrupts unit 0: unit 1 emulated, units >= 2 ignored |
| Black screen | Color renderbuffer attached BEFORE `renderbufferStorage:fromDrawable:` (both orders handled) |
| Matrices wrong / UNDEFINED instruction on the console | VFP short-vector mode (FPSCR.LEN=4): `tools/vfp_vector_patch.py <exe> source/vfp_vector_blocks.h`, then `vfp_vector_apply()` in patch.c |
| Image upside down / touches ignored | Game draws LandscapeLeft while reporting Right: `uikit_force_orientation(4)`; touches go to the delegate's `glView` |
| No sound | Empty audio route = silent switch on: `'rout'` returns "Speaker" |
| GPU crash, Vita powers off while loading | Guest heap too big: vitaGL starves. 144 MB was right for NBA JAM |
| ES1 renderer misses features | `gles_allow_es2 = 1`: vitaGL compiles the game's GLSL |
| Hooking mid-function | `macho_hook_orig` works on Thumb (copies 8-10 bytes of prologue, refuses PC-relative) |
| Controls | Do NOT simulate touches. Hook the game's own input (joystick update, button responders) and drive it from sceCtrl, mapping in config.txt (`parse_buttons`). Shake gestures: hook the high-pass filter output |
| config.txt not truncated by fopen "w" in Vita3K | `remove()` before rewriting |

### Lessons from NBA JAM 1.1.71 (iOS 8 build: stripped, PIE, libc++, ARC, GLKit)

| Symptom | Cause / fix (now in the template) |
|---|---|
| Imports unresolved, rebase guessed wrong | LC_DYLD_INFO_ONLY: macho_prep decodes rebase opcodes (exact), macho.c applies bind opcodes |
| "_main not found" | Stripped: LC_MAIN entry (`macho_entry()`) |
| No function names to hook | `macho_hook*("@0x<addr|1>", fn)` hooks by unslid address; `objc_replace_method()` for ObjC |
| Crash with no clue (Vita3K pc is unreliable) | `ux0:data/<slug>/trace.txt` + `objc_log_all = 1` from a patch: every message and import is logged with its guest caller (`macho_trace_import`) |
| ARC / blocks / GCD calls | `gcd_blocks.c` (retain/release no-ops, Block_copy, dispatch queues, groups, semaphores, timers) |
| std::__1 imports | `libcxx.c`: string (standard layout: byte0 bit0 = long, data at +8), ios_base/streambuf/sentries, mutex/condvar/thread, shared_ptr. Facets are __shared_count: ctype<char> widen is vtable index 7 |
| Heap objects overwritten right after a GLKView/UIView subclass is created | Non-fragile ivars: guest classes are compiled for the iOS superclass size; `slide_ivars()` moves their ivars past the host superclass (objc4 moveIvars) |
| No MainWindow.nib | UIApplicationMain calls application:didFinishLaunchingWithOptions:, UIWindow rootViewController finds the GL view |
| GLKViewController / GLKView | `glkit.inc` (own framebuffer in bindDrawable, frame loop in the UIKit run loop) |
| libpng abort() | setjmp/longjmp as raw asm imports (no thunk), zlib inflateReset2 |
| Heap exhausted in seconds | A thread spinning on -[NSRunLoop runMode:beforeDate:] (missing) creating NSDates: it now sleeps. Tools: `own_report()`, `objc_alloc_report()` |
| Image rotated 90 degrees and too big | iOS 8+ UIScreen is landscape: `-DGAME_LANDSCAPE_UI=ON` (480x320 screen/drawable, no rotation) |
| Info.plist unreadable | XML plists converted to binary by prepare_from_ipa.py |

### Performance lessons (NBA JAM 1.1.71 on the console: 52-55 -> 58.5-59.5 fps in matches)

Measure first (PERF + PROF lines, count_imports.txt): the GPU waited 0.1 ms per frame and the game did all its work
in the GLKit draw callback, so render scale and GL wrappers were not the problem.

| Finding | Fix (in the template) | Gain |
|---|---|---|
| Frames at ~17.6 ms with CPU to spare: the run loop tested "period - 2 ms since the last draw" and polled with 4 ms sleeps | GLKit frames have a due time (previous + period, no drift) and the loop sleeps exactly until it (`glk_next_due`, `glk_wait_us`) | Vita3K menu 56.8 -> 60.0 fps |
| ~5000 guest allocations per frame (new / delete / malloc / free / std::string copies), each locking an 8 MB owner table (cache misses) | Owner table off (`own_tracking`); double frees detected from newlib's chunk header (`chunk_in_use`: next chunk's PREV_INUSE), as glibc does | ~1-2 ms / frame |
| ~1000 sinf / cosf / `__sincosf_stret` per frame through newlib | `fast_sincosf` (Cephes, Cody-Waite reduction, max error 7.7e-8 over ±2700, newlib beyond ±8192) | part of the above |
| ~2000 `_Unwind_SjLj_Register/Unregister` per frame (every guest function with cleanups), plus memcpy / memset / memcmp / strlen, through the stack-aligning thunk | Raw imports (flag 1: the slot holds the host function, no thunk) for leaf functions that need no 8-byte stack alignment | part of the above |
| Micro-pauses of 0.1-0.4 s: every fopen in a 4404-file directory scans it on the Vita | `<dir>.pak` (tools/pack_dir.py, made by prepare_from_ipa.py for directories with 1000+ files) served by darwin.c `memfile_get`, plus a 24 MB LRU of small files | pauses gone |
| Archives re-opened and their index re-read for every resource; small scattered reads (5 ms each) of the animation archive | Global 64 KB block cache (24 MB) shared by all opens, parked read-only descriptors, files up to 12 MB kept whole in RAM (32 MB in all), bundle directories listed once for existence checks, 64 KB FILE buffers | |
| Background threads stealing the main thread's core | Guest threads (darwin.c `thread_tramp`), the GCD worker and the audio threads on user cores 1-2 | small, steadier frames |
| Pinning the main thread to core 0 alone | Reverted: it was slower (52-55 -> 50-52 fps); the main thread stays free to use any core | negative |
| Hitches in matches when a sound effect / music loop played the first time (5-15 ms, 144-231 ms for music: read from the .pak on the main thread) | `pak_prefetch_thread` (darwin.c) loads every .pak file not starting with `pak_prefetch_skip` (patch.c, NBA JAM: `VOICE_`) in the background at start, pinned in RAM (cap 24 MB; NBA JAM: 184 files, 19.6 MB, 1.3 s) | untested on console |
| fopen of a missing file in a packed directory scanned the 4404-entry directory (1.2 s) | A name absent from the .pak is ENOENT at once (`memfile_get` returns -1) | loading |
| vitaGL garbage collector on any core | `vglSetupGarbageCollector(.., cpu_light_mask())` | |
| 4th core | `cpu.c`: with the CapUnlocker kernel plugin (*KERNEL) a thread may use core 3 (`SCE_KERNEL_CPU_MASK_SYSTEM`); probed at start (fails with 0x80028025 without it, also in Vita3K). Then background threads use cores 1-3 and light ones (GC, watchdog, prefetch) core 3. config.txt `core3=auto\|off` | untested on console |

| ~180 ms hitches re-opening pause / options screens: the same PNGs decoded again (libpng in the game, ~35 ms per 256x256) | Decoded-pixel cache keyed by a hash of the PNG bytes (examples: NBA JAM patch.c `png_cache_init`: hook the game's LoadFromPNG to read + hash the stream, png_read_image copies the cached pixels, png_read_end skipped) | console untested |
| Where does the main thread's time go? | `profiler.c`: with CapUnlocker, DATA_PATH "profile.txt" samples the main thread ~1 kHz from core 3 (ThreadMgrForVM suspend / get context / resume) and logs `PROFILE` lines every 15 s (guest addresses unslid, eboot ones relative to main) | tool |

Memory: the caches grow to their caps (block 24 MB, small files 24 MB, whole files 32 MB); keep the guest heap
(`_newlib_heap_size_user`) large enough for them plus the game, and remember vitaGL needs the rest.

## Credits and licenses

See README.md. vitaGL is LGPL-3.0. ios-loader-boilerplate has no license file: ask MetalSyntax before
publishing. Never commit game files or artwork extracted from them.
