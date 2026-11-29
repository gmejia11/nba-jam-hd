/**
 * @file patch.c
 * @brief Game-specific code: hooks, memory patches, input mapping and per-frame logic.
 * @details Everything that depends on one particular game lives here; the rest of the loader is generic.
 *          See examples/ridge_racer_accelerated/patch.c for a complete real port.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>

#include "hle.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"
#include "patch.h"

// Extra imports the game needs that no generic module provides: {"_symbol", (uintptr_t)fn, 0}.
const import_entry patch_imports[] = {
    {"_patch_placeholder_", 0, 0},
};
const int patch_imports_count = sizeof(patch_imports) / sizeof(patch_imports[0]);

// ---------------------------------------------------------------- helpers

// Address of a global used by PIC code "ldr rX,[pc,#lit]; add rX,pc; ldr rX,[rX]": pass the literal's
// address and the address of the "add rX, pc" instruction (both unslid, as shown by tools/annotate_vita.py).
// Returns the address of the global (what the non-lazy pointer slot holds).
static inline uint32_t *pic_global(uint32_t lit_addr, uint32_t add_pc_addr) {
    uint32_t off = *(uint32_t *)(MACHO_SLIDE + lit_addr);
    uint32_t slot = MACHO_SLIDE + add_pc_addr + 4 + off;
    return *(uint32_t **)slot;
}

// ---------------------------------------------------------------- hooks (examples)
//
// macho_hook("<mangled symbol>", c_function) replaces a guest function. The C function gets the same
// arguments (AAPCS; floats as soft-float, so mark float-returning hooks SOFTFP). Typical first hooks:
//
//   // The game probes an iOS 3.x/4.x class to pick features/quality; our runtime doesn't have it.
//   static int my_isOS30(void) { return 1; }
//   macho_hook("__ZN7Service6isOS30Ev", my_isOS30);
//
//   // MSAA through glResolveMultisampleFramebufferAPPLE isn't emulated: use the single-sample path.
//   static int my_isMultiSampleValid(void) { return 0; }
//   macho_hook("__ZN7Service18isMultiSampleValidEv", my_isMultiSampleValid);
//
// Find candidates with: python3 -I tools/annotate_vita.py <executable> --find <text>

// ---------------------------------------------------------------- touch-only menus

// Physical buttons that press fixed points of the screen (landscape coordinates of the game, 480x320 on
// iPhone). Fill this in once you know where the game's menu buttons are (see the Ridge Racer example).
const patch_touch_button patch_touch_buttons[] = {
    {0, 0, 0, 0}, // placeholder (no button)
};
const int patch_touch_buttons_count = 0;

// Return 0 while the buttons are used for gameplay (driving, shooting, ...).
static uint8_t *gp_obj; // NBAJamGamepadControls (see gamepad_frame); +12 = enabled (in a match)
// In a match the buttons drive the game's gamepad scheme; elsewhere (menus) the loader's cursor / d-pad focus.
int patch_touch_buttons_active(void) { return 0; } // menus get key events (menu_frame), matches the gamepad

// Touches generated from the pad every input poll, for on-screen controls that move or that the game places at
// runtime (virtual sticks, gesture buttons): fill out[] with {id, landscape x, y}; keep an id while the finger is
// down. Typically: hook the control's constructor (macho_hook_orig) to learn where it is, then press / drag there.
// See examples/nba_elite_11/patch.c (3 LayerVStick: movement stick + 2 gesture buttons).
int patch_virtual_touches(const struct SceCtrlData *pad, patch_vtouch *out, int max) { return 0; }

// ---------------------------------------------------------------- lifecycle

void patch_debug_state(void) {}

// NBA JAM 1.1.71: the executable is stripped (no C++ symbols): game functions are patched by address (unslid
// offsets, MACHO_SLIDE + off) or, for Objective-C classes, with objc_replace_method.
static id ret_nil(id self, SEL s) { return NULL; }
static id ret_nil1(id self, SEL s, id a) { return NULL; }

// ---------------------------------------------------------------- controls: the game's own gamepad support
// NBA JAM 1.1.71 contains NBAJamGamepadControls (the Android 4.x gamepad scheme) but iOS never feeds it. Found by
// comparing with the Android libnbajam.so (symbols):
//   GameOptionSettings::GetControlStyle 0x12684a "ldr r0,[r0,#28]": patched to "movs r0,#2" (2 = gamepad scheme;
//     0 touch, 1 arcade) so GameState::SetInGameControls activates the gamepad controls;
//   NBAJamGamepadControls ctor 0x1b2168 (hooked: captures the instance), handleKeyEvent 0x1b24e0 (this, event)
//   with event {?, action (+4: 0 down / 1 up), keycode (+8)}; the stick is read from +24 (x) / +32 (y) floats;
//   +12 = enabled.
// Engine key codes (handleKeyEvent): 104 Y = shoot (hold to jump), 101 A = pass, 102 B = steal / shove,
// 100 X, 9 / -9 bumpers = turbo / elbow, 37-40 d-pad (left up right down).
#include <kubridge.h>
#define GP_HANDLE_KEY 0x1b24e1
static void *orig_gp_ctor;
static uint32_t my_gp_ctor(uint32_t self, uint32_t gs, uint32_t idx, uint32_t a3) {
    uint32_t r = call_guest(orig_gp_ctor, self, gs, idx, a3);
    gp_obj = (uint8_t *)self;
    l_info("controls: NBAJamGamepadControls %p (player %d)", (void *)self, (int)idx);
    return r;
}

static struct {
    const char *key;
    uint32_t buttons;
    int code;
} gp_map[] = { // defaults: the PS3 / Xbox 360 NBA Jam (2010, On Fire Edition) layout
    {"shoot", SCE_CTRL_SQUARE, 104},     {"pass", SCE_CTRL_CROSS, 101},      {"steal", SCE_CTRL_CIRCLE, 102},
    {"special", SCE_CTRL_TRIANGLE, 100}, {"turbo", SCE_CTRL_RTRIGGER, 9},
    {"elbow", SCE_CTRL_LTRIGGER, -9},
    // combo (code 0), its buttons do nothing else while all are held: pass, then shoot 0.25 s later (held until
    // the combo is released). The game's alley-oop (Android ShootActionRequest -> AlleyOopAction::CanDo) is a SHOT
    // by the player WITHOUT the ball, moving, while his team has it and an alley-oop animation fits: pass, run to
    // the rim, shoot. Off the ball, the shoot button alone does it.
    {"alleyoop", SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER, 0},                    {"dpad_left", SCE_CTRL_LEFT, 37},   {"dpad_up", SCE_CTRL_UP, 38},
    {"dpad_right", SCE_CTRL_RIGHT, 39},  {"dpad_down", SCE_CTRL_DOWN, 40},
};
static int gp_invert_y, gp_rstick_shoot = 1; // right stick up then down = shot (console "analog" scheme)
static uint32_t parse_buttons(const char *v) {
    static const struct {
        const char *name;
        uint32_t bit;
    } names[] = {{"cross", SCE_CTRL_CROSS},       {"circle", SCE_CTRL_CIRCLE}, {"square", SCE_CTRL_SQUARE},
                 {"triangle", SCE_CTRL_TRIANGLE}, {"l", SCE_CTRL_LTRIGGER},    {"r", SCE_CTRL_RTRIGGER},
                 {"start", SCE_CTRL_START},       {"select", SCE_CTRL_SELECT}, {"up", SCE_CTRL_UP},
                 {"down", SCE_CTRL_DOWN},         {"left", SCE_CTRL_LEFT},     {"right", SCE_CTRL_RIGHT},
                 {"none", 0}};
    uint32_t bits = 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", v);
    for (char *tok = strtok(buf, "+ \t\r\n"); tok; tok = strtok(NULL, "+ \t\r\n"))
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (!strcasecmp(tok, names[i].name))
                bits |= names[i].bit;
    return bits;
}
// config.txt: "<action>=<buttons joined with +>" lines (missing ones are appended with the defaults)
// config.txt controls block, versioned: an older block (another default layout) is replaced once by the current
// defaults; the user's edits of the current version are kept.
#define CONTROLS_VERSION 5 // 5: turbo R, elbow L, alley-oop L + R (user choice); 4: alley-oop L + cross
static void load_controls(void) {
    int n = sizeof(gp_map) / sizeof(gp_map[0]), version = 0;
    char line[256];
    static char keep[8192];
    int kn = 0;
    FILE *f = fopen(DATA_PATH "config.txt", "r");
    if (f) {
        while (fgets(line, sizeof(line), f))
            if (!strncmp(line, "controls_version=", 17))
                version = atoi(line + 17);
        rewind(f);
        while (fgets(line, sizeof(line), f)) {
            char key[64] = "";
            char *eq = strchr(line, '=');
            int ctl = !strncmp(line, "# controls", 10) || !strncmp(line, "# pass", 6) || !strncmp(line, "# cross", 7) ||
                      !strncmp(line, "# right stick", 13);
            if (eq && line[0] != '#') {
                snprintf(key, sizeof(key), "%.*s", (int)(eq - line), line);
                for (int i = 0; i < n; i++)
                    if (!strcmp(key, gp_map[i].key)) {
                        ctl = 1;
                        if (version == CONTROLS_VERSION)
                            gp_map[i].buttons = parse_buttons(eq + 1);
                    }
                if (!strcmp(key, "invert_y"))
                    ctl = 1, gp_invert_y = atoi(eq + 1) != 0;
                if (!strcmp(key, "rstick_shoot")) {
                    ctl = 1;
                    if (version == CONTROLS_VERSION)
                        gp_rstick_shoot = atoi(eq + 1) != 0;
                }
                if (!strcmp(key, "controls_version"))
                    ctl = 1;
            }
            if (!ctl && kn + (int)strlen(line) < (int)sizeof(keep) - 1)
                kn += snprintf(keep + kn, sizeof(keep) - kn, "%s", line);
        }
        fclose(f);
    }
    if (version == CONTROLS_VERSION)
        return;
    while (kn > 0 && (keep[kn - 1] == '\n' || keep[kn - 1] == '\r'))
        keep[--kn] = 0;
    remove(DATA_PATH "config.txt"); // fopen "w" did not truncate on Vita3K
    if (!(f = fopen(DATA_PATH "config.txt", "w")))
        return;
    static const char *bn[] = {"cross", "circle", "square", "triangle", "l", "r", "start", "select",
                               "up", "down", "left", "right"};
    static const uint32_t bb[] = {SCE_CTRL_CROSS, SCE_CTRL_CIRCLE, SCE_CTRL_SQUARE, SCE_CTRL_TRIANGLE,
                                  SCE_CTRL_LTRIGGER, SCE_CTRL_RTRIGGER, SCE_CTRL_START, SCE_CTRL_SELECT,
                                  SCE_CTRL_UP, SCE_CTRL_DOWN, SCE_CTRL_LEFT, SCE_CTRL_RIGHT};
    fprintf(f, "%s\n\n# controls (PS3 / Xbox 360 NBA Jam layout): shoot = hold to jump, release to shoot / block;\n"
               "# pass; steal = steal / shove (with the ball: spin move); special; turbo; elbow (the game's\n"
               "# second bumper, also turbo); alleyoop = pass, then shoot (hold all its buttons; run to the rim);\n"
               "# d-pad. Alley-oop by hand: without the ball, run to the rim and press shoot.\n"
               "# cross circle square triangle l r start select up down left right none (join with '+')\n"
               "controls_version=%d\n",
            keep, CONTROLS_VERSION);
    for (int i = 0; i < n; i++) {
        char v[96] = "";
        for (int k = 0; k < 12; k++)
            if (gp_map[i].buttons & bb[k])
                snprintf(v + strlen(v), sizeof(v) - strlen(v), "%s%s", v[0] ? "+" : "", bn[k]);
        fprintf(f, "%s=%s\n", gp_map[i].key, v[0] ? v : "none");
    }
    fprintf(f, "# right stick: flick up (jump) then let go / down (shot), like the console analog scheme\n"
               "rstick_shoot=%d\ninvert_y=%d\n",
            gp_rstick_shoot, gp_invert_y);
    fclose(f);
    l_info("controls: config.txt controls block written (version %d)", CONTROLS_VERSION);
}

// Key events go through the engine's own event queue, like on Android (BGAppDelegate::keyDown): menus
// (BGMenuButton::handleKeyEvent...) and the gamepad controls are its handlers. iOS has BGKeyEvent::TYPE but no
// BGKeyEvent class (no gamepad on iOS), so the loader makes the event: {vptr, action (+4: 0 down, 1 up), keycode
// (+8)} with a vtable {D1, D0 (guest delete), getType -> BGKeyEvent::TYPE}, allocated with the guest operator new
// (the queue deletes processed events). Queue: [[UIApplication sharedApplication] delegate] + 48, post 0x130ef4.
#define EVQ_POST 0x130ef5
#define NL_KEYEVENT_TYPE 0x438060 // non-lazy pointer to BGKeyEvent::TYPE (read in NBAJamGamepadControls::handleEvent)
static uint32_t key_vt[3];
static void *kev_d1(void *e) { return e; }
static void *kev_d0(void *e) {
    const import_entry *d = imports_lookup("__ZdlPv");
    if (d)
        ((void (*)(void *))d->addr)(e);
    return e;
}
static uint32_t kev_type(void *e) { return **(uint32_t **)(MACHO_SLIDE + NL_KEYEVENT_TYPE); }
static void post_key(int code, int down) {
    id app = (id)msg((id)objc_getClass("UIApplication"), "sharedApplication");
    id del = app ? (id)msg(app, "delegate") : NULL;
    if (!del)
        return;
    if (!key_vt[0]) {
        key_vt[0] = macho_native_thunk(kev_d1);
        key_vt[1] = macho_native_thunk(kev_d0);
        key_vt[2] = macho_native_thunk(kev_type);
    }
    const import_entry *nw = imports_lookup("__Znwm");
    uint32_t *ev = ((void *(*)(size_t))nw->addr)(16);
    ev[0] = (uint32_t)key_vt, ev[1] = down ? 0 : 1, ev[2] = (uint32_t)code;
    call_guest((void *)(MACHO_SLIDE + EVQ_POST), (uint32_t)del + 48, (uint32_t)ev, 0, 0);
}
static void gp_key(int code, int down) { post_key(code, down); }
static int gp_in_match;
// DEBUG: BGMenuController::handleEvent probe + scripted presses (DATA_PATH "autokeys.txt": "<frame> <code>" lines)
static void *orig_menu_he;
// BGMenuController: key events move the focus only in "focused objects" mode, which Android turns on when a
// gamepad is used (setFocusedObjectsEnabled 0x2a314; flag +236): turn it on at the first key event.
#define MENU_SET_FOCUS_ENABLED 0x2a315
static uint32_t my_menu_he(uint32_t self, uint32_t ev, uint32_t a2, uint32_t a3) {
    uint32_t *e = (uint32_t *)ev, *vt = e ? (uint32_t *)e[0] : NULL;
    if (vt == key_vt && !((uint8_t *)self)[236]) {
        call_guest((void *)(MACHO_SLIDE + MENU_SET_FOCUS_ENABLED), self, 1, 0, 0);
        l_info("menu: focus mode on (controller %p, %d focus objects)", (void *)self,
               (int)((((uint32_t *)self)[61] - ((uint32_t *)self)[60]) / 4));
    }
    uint32_t r = call_guest(orig_menu_he, self, ev, a2, a3);
    if (!log_debug_mode)
        return r;
    if (vt == key_vt)
        l_info("menu: key event code %d action %d -> %u (ctrl %p [232]=%d [236]=%d)", (int)e[2], (int)e[1], r,
               (void *)self, ((int *)self)[58], ((uint8_t *)self)[236]);
    return r;
}
// Menus: d-pad / left stick = arrow keys (37 left, 38 up, 39 right, 40 down, repeated while held), cross =
// enter (13), circle = back (8) - the codes BGMenuButton & co. handle on Android. As the Android gamepad (engine
// key map 102 L1 -> -9, 103 R1 -> 9, 100 Y -> 104, 99 X -> 100): L / R = bumpers (team select: previous / next
// team), triangle = Y, square = X.
static void autokeys(void) {
    static int loaded, n, next, frame;
    static int at[64], code[64];
    if (!loaded) {
        loaded = 1;
        FILE *f = fopen(DATA_PATH "autokeys.txt", "r");
        if (f) {
            while (n < 64 && fscanf(f, "%d %d", &at[n], &code[n]) == 2)
                n++;
            fclose(f);
            l_info("autokeys: %d scripted presses", n);
        }
    }
    frame++;
    while (next < n && frame >= at[next]) {
        l_info("autokeys: frame %d key %d", frame, code[next]);
        id app = (id)msg((id)objc_getClass("UIApplication"), "sharedApplication");
        uint8_t *q = (uint8_t *)msg(app, "delegate") + 48;
        l_info("  app %p delegate %p (%s)", app, q - 48, q - 48 ? class_getName(object_getClass((id)(q - 48))) : "nil");
        uint32_t **hb = *(uint32_t ***)q, **he = *(uint32_t ***)(q + 4);
        for (uint32_t **h = hb; h < he && h - hb < 16; h++)
            l_info("  handler %d: %p handleEvent 0x%X", (int)(h - hb), *h,
                   *h ? (unsigned)((*(uint32_t **)*h)[0] - MACHO_SLIDE) : 0);
        post_key(code[next], 1), post_key(code[next], 0);
        next++;
    }
}
static void menu_frame(void) {
    static uint32_t prev;
    autokeys();
    static uint64_t next_repeat;
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t b = pad.buttons;
    if (pad.lx < 40) b |= SCE_CTRL_LEFT;
    if (pad.lx > 216) b |= SCE_CTRL_RIGHT;
    if (pad.ly < 40) b |= SCE_CTRL_UP;
    if (pad.ly > 216) b |= SCE_CTRL_DOWN;
    static const struct { uint32_t bit; int code, repeat; } m[] = {
        {SCE_CTRL_LEFT, 37, 1}, {SCE_CTRL_UP, 38, 1}, {SCE_CTRL_RIGHT, 39, 1}, {SCE_CTRL_DOWN, 40, 1},
        {SCE_CTRL_CROSS, 13, 0}, {SCE_CTRL_CIRCLE, 8, 0}, {SCE_CTRL_START, 27, 0},
        {SCE_CTRL_LTRIGGER, -9, 1}, {SCE_CTRL_RTRIGGER, 9, 1}, {SCE_CTRL_TRIANGLE, 104, 0}, {SCE_CTRL_SQUARE, 100, 0}};
    uint64_t now = sceKernelGetProcessTimeWide();
    int rep = now >= next_repeat;
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        int on = (b & m[i].bit) != 0, was = (prev & m[i].bit) != 0;
        if (on && !was) {
            post_key(m[i].code, 1);
            next_repeat = now + 400000;
        } else if (on && m[i].repeat && rep) {
            post_key(m[i].code, 0), post_key(m[i].code, 1);
            next_repeat = now + 120000;
        } else if (!on && was)
            post_key(m[i].code, 0);
    }
    prev = b;
}

static void gamepad_frame(void) {
    static uint32_t prev;
    if (!gp_obj || !gp_obj[12]) {
        gp_in_match = 0;
        menu_frame();
        if (!gp_obj)
            return;
    }
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    float x = (pad.lx - 128) / 127.0f, y = (pad.ly - 128) / 127.0f;
    if (fabsf(x) < 0.15f)
        x = 0;
    if (fabsf(y) < 0.15f)
        y = 0;
    if (x > 1) x = 1;
    if (y > 1) y = 1;
    *(float *)(gp_obj + 24) = x;
    *(float *)(gp_obj + 32) = gp_invert_y ? y : -y; // the game's Y axis points up
    if (!gp_obj[12]) { // scheme not enabled (menus, cut scenes): forget held buttons
        prev = pad.buttons;
        return;
    }
    gp_in_match = 1;
    // START = the Android back key, as in the Android port: AKEYCODE_BACK (4) is translated by the engine to 27
    // (escape; BGAppDelegate key map: 4->27, 96->13, 97->8, 99->100, 100->104, 19..22->38,40,37,39, 102->-9,
    // 103->9) and pauses the match
    if ((pad.buttons & SCE_CTRL_START) != (prev & SCE_CTRL_START)) {
        if (pad.buttons & SCE_CTRL_START)
            l_info("controls: START -> key 27 (back / pause)");
        post_key(27, (pad.buttons & SCE_CTRL_START) != 0);
    }
    // combos first: while one is held its buttons are masked from the single-button actions
    uint32_t eff = pad.buttons;
    static uint32_t prev_eff, combo_on, suppress;
    static uint64_t combo_shoot_at;
    static int combo_shooting;
    for (unsigned i = 0; i < sizeof(gp_map) / sizeof(gp_map[0]); i++) {
        uint32_t b = gp_map[i].buttons;
        if (gp_map[i].code || !b)
            continue;
        int on = (pad.buttons & b) == b, was = (combo_on >> i) & 1;
        if (on)
            eff &= ~b;
        if (on && !was) {
            gp_key(101, 1), gp_key(101, 0); // pass
            combo_shoot_at = sceKernelGetProcessTimeWide() + 250000;
            l_info("controls: alley-oop (pass, then shoot)");
        } else if (on && combo_shoot_at && sceKernelGetProcessTimeWide() >= combo_shoot_at) {
            gp_key(104, 1); // shoot: the alley-oop jump once the ball is the teammate's
            combo_shoot_at = 0, combo_shooting = 1;
        } else if (!on && was) {
            if (combo_shooting)
                gp_key(104, 0);
            combo_shoot_at = 0, combo_shooting = 0;
            suppress |= pad.buttons & b; // still held after the combo: masked until released (no stray pass)
        }
        combo_on = (combo_on & ~(1u << i)) | ((uint32_t)on << i);
    }
    suppress &= pad.buttons;
    eff &= ~suppress;
    for (unsigned i = 0; i < sizeof(gp_map) / sizeof(gp_map[0]); i++) {
        uint32_t b = gp_map[i].buttons;
        if (!b || !gp_map[i].code)
            continue;
        int now = (eff & b) != 0, was = (prev_eff & b) != 0;
        if (now != was)
            gp_key(gp_map[i].code, now);
    }
    prev_eff = eff;
    // right stick shot: up = start the jump (shoot key down), back to the centre / down = release (shot)
    static int rs_held;
    if (gp_rstick_shoot) {
        if (!rs_held && pad.ry < 50)
            gp_key(104, 1), rs_held = 1;
        else if (rs_held && pad.ry > 100)
            gp_key(104, 0), rs_held = 0;
    }
    prev = pad.buttons;
}

static void png_cache_init(void);
void patch_init(void) {
    l_info("Initializing game patches (NBA JAM 1.1.71)...");
    extern int gles_allow_es2;
    gles_allow_es2 = 1; // the game's renderer is GLES2 only (EAGLContext initWithAPI:2), vitaGL compiles its GLSL
    // res/audio.pak prefetch (darwin.c): sound effects and music (~20 MB) are loaded in the background at start;
    // the 4220 commentary lines (VOICE_*, 90 MB) stay in the LRU cache
    extern const char *pak_prefetch_skip;
    pak_prefetch_skip = "VOICE_";
    // Crash reporting / analytics SDKs: nothing to report to on the Vita (Fabric's start-up hangs here)
    objc_replace_method("Fabric", "with:", 1, ret_nil1);
    objc_replace_method("Fabric", "sharedSDK", 1, ret_nil);

    // controls: always the gamepad scheme, fed from the Vita buttons (see gamepad_frame)
    load_controls();
    uint16_t movs_r0_2 = 0x2002; // GetControlStyle: "ldr r0,[r0,#28]" -> "movs r0,#2"
    kuKernelCpuUnrestrictedMemcpy((void *)(MACHO_SLIDE + 0x12684a), &movs_r0_2, 2);
    kuKernelFlushCaches((void *)(MACHO_SLIDE + 0x12684a), 2);
    orig_gp_ctor = macho_hook_orig("@0x1b2169", my_gp_ctor);
    orig_menu_he = macho_hook_orig("@0x2a371", my_menu_he); // menu key events: focus mode
    png_cache_init();
}

// ---------------------------------------------------------------- decoded PNG cache
// BGOGLES2Texture2D::LoadFromPNG(BGSmartPtr<BGIOStream>) 0xcb690 (found by its libpng calls, compared with the
// Android LoadFromPNG; 0x1029a0 is an identical copy in another class, not called): needs 8-bit RGBA, MALLOCs one w*4*h buffer + a row table (rows[i] = buf + i*w*4), then
// png_read_image 0xfdfdc, png_read_end 0xfe090, premultiplies and uploads. The decode costs ~35 ms per 256x256
// image on the console, on the main thread: the pause / options screens re-decode the same 4 images every time
// (~180 ms hitch). The wrapper reads the whole PNG first (stream vtable: +8 read(buf, n), +32 seek(pos),
// +36 available()), hashes it, and png_read_image copies the pixels from the cache on a hit (png_read_end skipped).
#define PNG_READ_IMAGE 0xfdfdd
#define PNG_READ_END 0xfe091
#define PNG_CACHE_TOTAL (12 * 1024 * 1024)
#define PNG_CACHE_MAX_IMG (1024 * 1024)
#define PNG_SLOTS 128
static void *orig_png_load, *orig_png_load2, *orig_png_read_image, *orig_png_read_end;
static struct png_ent {
    uint32_t h1, h2, len, w, h, stamp;
    uint8_t *pix;
} png_tab[PNG_SLOTS];
static uint32_t png_total, png_clock, png_hits, png_misses;
static pthread_mutex_t png_mtx = PTHREAD_MUTEX_INITIALIZER;
// per load (threads load textures too): the key of the PNG being decoded, and whether it came from the cache
typedef struct {
    uint32_t h1, h2, len, w, h;
    int valid, served;
} png_cur;
static pthread_key_t png_tls;
static png_cur *png_current(void) {
    png_cur *c = pthread_getspecific(png_tls);
    if (!c) {
        c = calloc(1, sizeof(*c));
        pthread_setspecific(png_tls, c);
    }
    return c;
}
static void png_hash(const uint8_t *p, uint32_t n, uint32_t *h1, uint32_t *h2) {
    uint32_t a = 2166136261u, b = 0x9E3779B9u ^ n;
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        a = (a ^ w) * 16777619u;
        b = (b + w) * 0x85EBCA6Bu;
        b ^= b >> 13;
    }
    for (; i < n; i++)
        a = (a ^ p[i]) * 16777619u, b = (b + p[i]) * 0xC2B2AE35u;
    *h1 = a, *h2 = b;
}
static uint32_t png_load_common(void *orig, uint32_t self, uint32_t sp, uint32_t a2, uint32_t a3) {
    png_cur *c = png_current();
    c->valid = c->served = 0;
    uint32_t stream = sp ? *(uint32_t *)sp : 0;
    uint32_t *vt = stream ? *(uint32_t **)stream : NULL;
    if (vt) {
        int avail = (int)call_guest((void *)vt[9], stream, 0, 0, 0); // available()

        if (avail >= 33 && avail <= 8 * 1024 * 1024) {
            uint8_t *buf = malloc(avail);
            int got = buf ? (int)call_guest((void *)vt[2], stream, (uint32_t)buf, avail, 0) : 0; // read
            call_guest((void *)vt[8], stream, 0, 0, 0);                                         // seek(0)
            if (got == avail && !memcmp(buf, "\x89PNG", 4) && !memcmp(buf + 12, "IHDR", 4)) {
                c->w = (buf[16] << 24) | (buf[17] << 16) | (buf[18] << 8) | buf[19];
                c->h = (buf[20] << 24) | (buf[21] << 16) | (buf[22] << 8) | buf[23];
                c->len = avail;
                png_hash(buf, avail, &c->h1, &c->h2);
                c->valid = c->w && c->h && c->w * c->h * 4 <= PNG_CACHE_MAX_IMG;
            }
            free(buf);
        }
    }
    uint32_t r = call_guest(orig, self, sp, a2, a3);
    c->valid = c->served = 0;
    return r;
}
static uint32_t my_png_load(uint32_t self, uint32_t sp, uint32_t a2, uint32_t a3) {
    return png_load_common(orig_png_load, self, sp, a2, a3);
}
static uint32_t my_png_load2(uint32_t self, uint32_t sp, uint32_t a2, uint32_t a3) {
    return png_load_common(orig_png_load2, self, sp, a2, a3);
}
static uint32_t my_png_read_image(uint32_t png, uint32_t rows_p, uint32_t a2, uint32_t a3) {
    png_cur *c = png_current();
    uint8_t **rows = (uint8_t **)rows_p;
    uint32_t stride = c->w * 4;
    int ok = c->valid && rows && rows[0] && (c->h == 1 || rows[1] - rows[0] == (int)stride) &&
             rows[c->h - 1] == rows[0] + (c->h - 1) * stride;
    if (ok) {
        pthread_mutex_lock(&png_mtx);
        for (int i = 0; i < PNG_SLOTS; i++) {
            struct png_ent *e = &png_tab[i];
            if (e->pix && e->h1 == c->h1 && e->h2 == c->h2 && e->len == c->len && e->w == c->w && e->h == c->h) {
                memcpy(rows[0], e->pix, stride * c->h);
                e->stamp = ++png_clock;
                c->served = 1;
                png_hits++;
                break;
            }
        }
        uint32_t hits = png_hits;
        pthread_mutex_unlock(&png_mtx);
        if (c->served) {
            if (hits <= 10 || hits % 50 == 0)
                l_info("png: %ux%u from the cache (%u hits)", (unsigned)c->w, (unsigned)c->h, (unsigned)hits);
            return 0;
        }
    }
    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t r = call_guest(orig_png_read_image, png, rows_p, a2, a3);
    uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    if (!ok)
        return r;
    uint32_t size = stride * c->h;
    uint8_t *pix = malloc(size);
    if (!pix)
        return r;
    memcpy(pix, rows[0], size);
    pthread_mutex_lock(&png_mtx);
    png_misses++;
    while (png_total + size > PNG_CACHE_TOTAL) { // evict the least recently used
        struct png_ent *lru = NULL;
        for (int i = 0; i < PNG_SLOTS; i++)
            if (png_tab[i].pix && (!lru || png_tab[i].stamp < lru->stamp))
                lru = &png_tab[i];
        if (!lru)
            break;
        png_total -= lru->w * lru->h * 4;
        free(lru->pix);
        lru->pix = NULL;
    }
    struct png_ent *slot = NULL;
    for (int i = 0; i < PNG_SLOTS && !slot; i++)
        if (!png_tab[i].pix)
            slot = &png_tab[i];
    if (!slot) { // all slots used: replace the oldest
        for (int i = 0; i < PNG_SLOTS; i++)
            if (!slot || png_tab[i].stamp < slot->stamp)
                slot = &png_tab[i];
        png_total -= slot->w * slot->h * 4;
        free(slot->pix);
    }
    *slot = (struct png_ent){c->h1, c->h2, c->len, c->w, c->h, ++png_clock, pix};
    png_total += size;
    uint32_t hits = png_hits, misses = png_misses, total = png_total;
    pthread_mutex_unlock(&png_mtx);
    if (misses <= 40 || misses % 50 == 0)
        l_info("png: decoded %ux%u in %u ms (cache: %u hits, %u decodes, %u KB)", (unsigned)c->w, (unsigned)c->h,
               (unsigned)(us / 1000), (unsigned)hits, (unsigned)misses, (unsigned)(total / 1024));
    return r;
}
static uint32_t my_png_read_end(uint32_t png, uint32_t info, uint32_t a2, uint32_t a3) {
    png_cur *c = png_current();
    if (c->served) // pixels came from the cache: the IDAT data was never read, nothing to finish
        return 0;
    return call_guest(orig_png_read_end, png, info, a2, a3);
}
static void png_cache_init(void) {
    pthread_key_create(&png_tls, NULL);
    orig_png_read_image = macho_hook_orig("@0xfdfdd", my_png_read_image);
    orig_png_read_end = macho_hook_orig("@0xfe091", my_png_read_end);
    orig_png_load = macho_hook_orig("@0x1029a1", my_png_load);
    orig_png_load2 = macho_hook_orig("@0xcb691", my_png_load2); // the copy the game uses (0x1029a0 is not called)
    if (!orig_png_read_image || !orig_png_read_end || !orig_png_load || !orig_png_load2)
        l_warn("png: cache hooks failed (%p %p %p %p)", orig_png_read_image, orig_png_read_end, orig_png_load,
               orig_png_load2);
}

// Called once per run-loop iteration (about once per game frame).
#include <malloc.h>
void patch_frame(void) {
    static int frame;
    gamepad_frame();
    if (++frame % 1800 == 1) {
        struct mallinfo mi = mallinfo();
        l_info("MEM frame %d: heap used %u KB, free %u KB", frame, (unsigned)(mi.uordblks / 1024),
               (unsigned)(mi.fordblks / 1024));
        // leak hunting: own_report() (darwin.c, guest blocks by caller), objc_alloc_report() (objc_rt.c)
    }
}

// uikit.c maps the left stick / d-pad to a tilt on the accelerometer Y axis; adjust or flip it here.
void patch_accelerometer(double *x, double *y, double *z) {}
