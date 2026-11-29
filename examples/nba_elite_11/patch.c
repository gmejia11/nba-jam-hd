/**
 * @file patch.c
 * @brief Game-specific code: hooks, memory patches, input mapping and per-frame logic.
 * @details Everything that depends on one particular game lives here; the rest of the loader is generic.
 *          See examples/ridge_racer_accelerated/patch.c for a complete real port.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/ctrl.h>

#include "hle.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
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
// the virtual cursor (right stick + CROSS) is off while the match's virtual sticks are on screen
static int any_vstick_visible(void);
int patch_touch_buttons_active(void) { return !any_vstick_visible(); }

// ---------------------------------------------------------------- lifecycle

void patch_debug_state(void) {}

// ---------------------------------------------------------------- virtual sticks (LayerVStick)

// GameController::load creates three LayerVStick(int, int, int, int): the movement stick (0, 65, 480, 320), then
// button A and button B (0, 0, 130, 130 each). Their on-screen rectangle (landscape points: x, y, w, h) is kept at
// +0x2F0; observed: movement 0,65,240,255, A 360,200,130,130 (lower right), B 360,95,130,130 (upper right).
// The pad drives them with touches:
//   left stick or D-pad ............. movement stick (finger down at its origin, moved in the stick direction)
//   CROSS ........................... button A (pass; tap / hold)        CIRCLE ..... button B (shot)
//   right stick ..................... swipe on button A in that direction
//   SQUARE .......................... swipe on button A in the movement direction (up when not moving)
//   L / R ........................... swipe left / right on button B; L or R held + right stick = swipe on B
enum { VS_MOVE, VS_A, VS_B, VS_N };
static uint32_t *vstick[VS_N];
static int vstick_visible[VS_N];
static int next_button = VS_A;
static void *orig_vstick_ctor, *orig_vstick_visible, *orig_vstick_dtor;
static int vstick_slot(uint32_t *self) {
    for (int i = 0; i < VS_N; i++)
        if (vstick[i] == self)
            return i;
    return -1;
}
static uint32_t nba_vstick_ctor(uint32_t *self, int a, int b, int c, int d) {
    l_info("LayerVStick(%p) ctor(%d, %d, %d, %d)", self, a, b, c, d);
    if (c == 480) { // the movement stick is created first, then A and B
        vstick[VS_MOVE] = self, vstick_visible[VS_MOVE] = 0;
        next_button = VS_A;
    } else if (next_button < VS_N) {
        vstick[next_button] = self, vstick_visible[next_button] = 0;
        next_button++;
    }
    return call_guest6(orig_vstick_ctor, (uint32_t)self, a, b, c, d, 0);
}
static void nba_vstick_visible(uint32_t *self, int visible) {
    int i = vstick_slot(self);
    if (i >= 0 && vstick_visible[i] != (visible & 0xFF))
        l_info("vstick %d visible %d", i, visible & 0xFF);
    if (i >= 0)
        vstick_visible[i] = visible & 0xFF;
    call_guest(orig_vstick_visible, (uint32_t)self, visible, 0, 0);
}
static uint32_t nba_vstick_dtor(uint32_t *self) {
    int i = vstick_slot(self);
    if (i >= 0)
        vstick[i] = NULL, vstick_visible[i] = 0;
    return call_guest(orig_vstick_dtor, (uint32_t)self, 0, 0, 0);
}
// on-screen rectangle of a stick (landscape points)
static int vstick_rect(int i, float r[4]) {
    // the movement stick is never shown with setVisible(1): it is active whenever the buttons are
    if (!vstick[i] || (i != VS_MOVE && !vstick_visible[i]))
        return 0;
    const int32_t *f = (const int32_t *)((uint8_t *)vstick[i] + 0x2F0);
    if (f[2] <= 0 || f[3] <= 0 || f[2] > 480 || f[3] > 480)
        return 0;
    r[0] = f[0], r[1] = f[1], r[2] = f[2], r[3] = f[3];
    return 1;
}
static int any_vstick_visible(void) {
    for (int i = VS_A; i < VS_N; i++)
        if (vstick[i] && vstick_visible[i])
            return 1;
    return 0;
}

// One virtual finger: down at (x0, y0) on its first frame, then at (x0 + dx, y0 + dy) while held.
typedef struct {
    int down, frames, id;
} vfinger;
static vfinger fingers[8];
static int finger_serial = 1;
static int finger(int slot, int held, float x0, float y0, float dx, float dy, patch_vtouch *out) {
    vfinger *f = &fingers[slot];
    if (!held) {
        f->down = 0;
        return 0;
    }
    if (!f->down) { // new touch: new id
        f->down = 1, f->frames = 0;
        f->id = (finger_serial++ & 0xFF) << 4 | slot;
    }
    out->id = f->id;
    // the first frame touches the origin (touchesBegan), the stick offset follows from the second one
    out->lx = x0 + (f->frames ? dx : 0);
    out->ly = y0 + (f->frames ? dy : 0);
    f->frames++;
    return 1;
}

int patch_virtual_touches(const struct SceCtrlData *pad_, patch_vtouch *out, int max) {
    const SceCtrlData *pad = (const SceCtrlData *)pad_;
    float r[4];
    int n = 0;
    if (max < 5 || !any_vstick_visible()) {
        for (int i = 0; i < 8; i++)
            fingers[i].down = 0;
        return 0;
    }
    float mvx = 0, mvy = 0; // movement direction (for SQUARE's swipe)
    // movement: left stick (analog), finger origin inside the stick's area near its lower-left corner
    if (vstick_rect(VS_MOVE, r)) {
        float x = (pad->lx - 128) / 128.0f, y = (pad->ly - 128) / 128.0f;
        if (x * x + y * y < 0.25f * 0.25f) { // stick centred: the D-pad moves too (diagonals normalised below)
            x = (pad->buttons & SCE_CTRL_RIGHT ? 1.0f : 0) - (pad->buttons & SCE_CTRL_LEFT ? 1.0f : 0);
            y = (pad->buttons & SCE_CTRL_DOWN ? 1.0f : 0) - (pad->buttons & SCE_CTRL_UP ? 1.0f : 0);
        }
        float mag = sqrtf(x * x + y * y);
        int held = mag > 0.25f;
        if (mag > 1.0f)
            x /= mag, y /= mag;
        if (held)
            mvx = x, mvy = y;
        const float R = 45.0f;
        float ox = r[0] + 75.0f, oy = r[1] + r[3] - 75.0f;
        n += finger(0, held, ox, oy, x * R, y * R, &out[n]);
    } else
        fingers[0].down = 0;
    // right stick: swipe on A, or on B while L / R is held
    float sx = (pad->rx - 128) / 128.0f, sy = (pad->ry - 128) / 128.0f;
    int shoulder = (pad->buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) != 0;
    int rswipe = sx * sx + sy * sy > 0.5f * 0.5f;
    float rm = rswipe ? 50.0f / sqrtf(sx * sx + sy * sy) : 0;
    // button A (pass): CROSS (tap / hold)
    if (vstick_rect(VS_A, r)) {
        float cx = r[0] + r[2] / 2, cy = r[1] + (r[1] + r[3] > 320 ? (320 - r[1]) : r[3]) / 2;
        n += finger(1, (pad->buttons & SCE_CTRL_CROSS) != 0, cx, cy, 0, 0, &out[n]);
        float ax = 0, ay = 0;
        int aswipe = 0;
        if (rswipe && !shoulder)
            ax = sx * rm, ay = sy * rm, aswipe = 1;
        else if (pad->buttons & SCE_CTRL_SQUARE) {
            float m = sqrtf(mvx * mvx + mvy * mvy);
            ax = m > 0 ? mvx / m * 50.0f : 0, ay = m > 0 ? mvy / m * 50.0f : -50.0f, aswipe = 1;
        }
        n += finger(2, aswipe, cx, cy, ax, ay, &out[n]);
    } else
        fingers[1].down = fingers[2].down = 0;
    // button B (shot): CIRCLE (tap / hold); L / R = swipe left / right, L or R + right stick = swipe any way
    if (vstick_rect(VS_B, r)) {
        float cx = r[0] + r[2] / 2, cy = r[1] + r[3] / 2, dx = 0, dy = 0;
        if (shoulder && rswipe)
            dx = sx * rm, dy = sy * rm;
        else if (shoulder)
            dx = (pad->buttons & SCE_CTRL_RTRIGGER ? 50.0f : 0) - (pad->buttons & SCE_CTRL_LTRIGGER ? 50.0f : 0);
        n += finger(3, (pad->buttons & SCE_CTRL_CIRCLE) != 0, cx, cy, 0, 0, &out[n]);
        n += finger(4, shoulder && (dx || dy), cx, cy, dx, dy, &out[n]);
    } else
        fingers[3].down = fingers[4].down = 0;
    return n;
}

void patch_init(void) {
    l_info("Initializing game patches...");
    orig_vstick_ctor = macho_hook_orig("__ZN11LayerVStickC2Eiiii", nba_vstick_ctor);
    orig_vstick_visible = macho_hook_orig("__ZN11LayerVStick10setVisibleEb", nba_vstick_visible);
    orig_vstick_dtor = macho_hook_orig("__ZN11LayerVStickD1Ev", nba_vstick_dtor);
    // macho_hook(...);
}

// Called once per run-loop iteration (about once per game frame).
void patch_frame(void) {}

// uikit.c maps the left stick / d-pad to a tilt on the accelerometer Y axis; adjust or flip it here.
void patch_accelerometer(double *x, double *y, double *z) {}
