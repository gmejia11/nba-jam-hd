/**
 * @file patch.c
 * @brief Game-specific code: hooks, memory patches, input mapping and per-frame logic.
 * @details Everything that depends on one particular game lives here; the rest of the loader is generic.
 *          See examples/ridge_racer_accelerated/patch.c for a complete real port.
 */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <psp2/ctrl.h>
#include <psp2/kernel/threadmgr.h>

#include <kubridge.h>

#include "hle.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"
#include "patch.h"

static void fix_stripped_mesh_alloc(void);
static void fix_vfp_vector_blocks(void);
static void load_controls(void);
static void *my_aligned_malloc(uint32_t n);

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

// ---------------------------------------------------------------- PhysFS (statically linked: res/a, g, ga, i, d are zips)

// PhysFS keeps its last error for PHYSFS_getLastError(); the game only prints it, so log it instead.
static void my_PHYSFS_setError(const char *err) {
    if (err)
        l_warn("PhysFS error: %s (caller 0x%X)", err, (uint32_t)__builtin_return_address(0) - MACHO_SLIDE);
}


// ---------------------------------------------------------------- VFP short vectors
//
// 116 blocks of the game's math code (matrices, skinning: vfpmathlibrary style) run with FPSCR.LEN = 4. The Vita's
// Cortex-A9 has no VFP short-vector mode (UNDEFINED instruction on the console, in BMMatrixOrthoRH at boot) and
// Vita3K computes only the first element (wrong matrices). tools/vfp_vector_patch.py unrolls every block into scalar
// code (source/vfp_vector_blocks.h); here each one is copied to the thunk arena, followed by a jump back, and the
// original block starts with a jump to it.
#include "vfp_vector_blocks.h" // generated: python3 -I tools/vfp_vector_patch.py <executable> source/vfp_vector_blocks.h
static void fix_vfp_vector_blocks(void) { vfp_vector_apply(vfp_vec_blocks, VFP_VEC_BLOCKS); }

// ---------------------------------------------------------------- render queues
//
// BGRenderQueueManager keeps up to 10 BGIRenderQueue* (+0..+36, count at +40); BGScene::EndScene registers the scene's
// queues and -[BGAppDelegate renderView:] draws and clears them every frame. At match start a scene can be destroyed
// (loader thread) while its queues are still registered: on iOS the freed memory still held the vtable and the call
// went through; here the block is reused at once and the vtable is garbage (crash in Draw). Draw is reimplemented
// (same loop) skipping queues whose vtable is not inside the game image.
#define IMG_LO (MACHO_SLIDE + 0x1000)
#define IMG_HI (MACHO_SLIDE + 0x42e000)
static int ptr_ok(uint32_t p) { return p >= 0x81000000u && p < 0xA0000000u && !(p & 3); }
static void my_RenderQueueManager_Draw(uint8_t *self) {
    uint32_t n = *(uint32_t *)(self + 40);
    for (uint32_t i = 0; i < n && i < 10; i++) {
        uint32_t q = ((uint32_t *)self)[i];
        uint32_t vt = ptr_ok(q) ? *(uint32_t *)q : 0;
        if (vt < IMG_LO || vt >= IMG_HI || (vt & 3)) {
            static int warned;
            if (warned++ < 10)
                l_warn("render queue %u (%p) is gone (vtable 0x%08X): skipped", i, (void *)q, vt);
            continue;
        }
        call_guest((void *)((uint32_t *)vt)[3], q, 0, 0, 0); // BGIRenderQueue::Draw
        n = *(uint32_t *)(self + 40);
    }
}

// DIAG: BGRenderQueueManager::AddRenderQueue (array of 10 at +0, count at +40)
static void my_AddRenderQueue(uint8_t *self, uint32_t q) {
    uint32_t n = *(uint32_t *)(self + 40);
    if (n >= 10)
        return;
    uint32_t vt = ptr_ok(q) ? *(uint32_t *)q : 0;
    if (vt < IMG_LO || vt >= IMG_HI || (vt & 3)) {
        static int w;
        if (w++ < 10)
            l_warn("AddRenderQueue: queue %p is dead (vtable 0x%08X): not registered", (void *)q, vt);
        return;
    }
    ((uint32_t *)self)[n] = q;
    *(uint32_t *)(self + 40) = n + 1;
}

// DIAG: queue destructors (deleting D0 / complete D1) outside BGRenderQueueManager::Clear, with a guest
// backtrace from the caller's r7 frame chain (an asm shim saves r7/lr before the C prologue changes them).
static void *orig_rq_d0, *orig_rq_d1, *orig_rq2_d0, *orig_rq2_d1;
uint32_t g_entry_r7, g_entry_lr;
static volatile int in_mgr_clear;
static int queue_registered(uint32_t q) {
    uint32_t *mgr = (uint32_t *)(MACHO_SLIDE + 0x392840); // BGSingleton<BGRenderQueueManager>::lInstance
    for (uint32_t i = 0; i < mgr[10] && i < 10; i++)
        if (mgr[i] == q)
            return (int)i + 1;
    return 0;
}
static void guest_backtrace(uint32_t r7, uint32_t lr) {
    char line[256];
    int o = snprintf(line, sizeof(line), "lr 0x%X:", lr - MACHO_SLIDE);
    for (int i = 0; i < 8 && ptr_ok(r7) && o < 230; i++) {
        uint32_t ret = ((uint32_t *)r7)[1];
        o += snprintf(line + o, sizeof(line) - o, " 0x%X", ret - MACHO_SLIDE);
        r7 = ((uint32_t *)r7)[0];
    }
    l_warn("  backtrace %s", line);
}
// A destroyed queue is removed from the manager, so Draw / Clear can never reach a dead one (the engine relies on
// EndScene -> Draw -> Clear(true) staying in step; at the loading -> match transition they did not, and a queue
// deleted by one Clear stayed registered: use after free, double delete, heap corruption).
static void queue_unregister(uint32_t q) {
    uint32_t *mgr = (uint32_t *)(MACHO_SLIDE + 0x392840);
    uint32_t n = mgr[10] > 10 ? 10 : mgr[10], o = 0;
    for (uint32_t i = 0; i < n; i++)
        if (mgr[i] != q)
            mgr[o++] = mgr[i];
    for (uint32_t i = o; i < n; i++)
        mgr[i] = 0;
    mgr[10] = o;
}
static uint32_t rq_dtor(void *orig, const char *what, uint32_t self) {
    uint32_t r7 = g_entry_r7, lr = g_entry_lr;
    int reg = queue_registered(self);
    if (reg && !in_mgr_clear) {
        static int n;
        if (n++ < 10) {
            l_warn("%s(%p) while registered as queue %d (outside Clear): unregistered", what, (void *)self, reg - 1);
            guest_backtrace(r7, lr);
        }
        queue_unregister(self);
    }
    return call_guest(orig, self, 0, 0, 0);
}
uint32_t my_rq_d0(uint32_t s) { return rq_dtor(orig_rq_d0, "~BGRenderQueue D0", s); }
uint32_t my_rq_d1(uint32_t s) { return rq_dtor(orig_rq_d1, "~BGRenderQueue D1", s); }
uint32_t my_rq2_d0(uint32_t s) { return rq_dtor(orig_rq2_d0, "~BGRenderQueue2D D0", s); }
uint32_t my_rq2_d1(uint32_t s) { return rq_dtor(orig_rq2_d1, "~BGRenderQueue2D D1", s); }
#define SHIM(name, target)                                                                                       \
    __asm__(".text\n.thumb\n.thumb_func\n.global " #name "\n" #name ":\n"                                         \
            "ldr r12, =g_entry_r7\nstr r7, [r12]\nldr r12, =g_entry_lr\nstr lr, [r12]\nb.w " #target "\n.ltorg\n")
SHIM(shim_rq_d0, my_rq_d0);
SHIM(shim_rq_d1, my_rq_d1);
SHIM(shim_rq2_d0, my_rq2_d0);
SHIM(shim_rq2_d1, my_rq2_d1);
extern void shim_rq_d0(void), shim_rq_d1(void), shim_rq2_d0(void), shim_rq2_d1(void);
// BGRenderQueueManager::Clear(bool del): deletes (vtable[1]) the registered queues when del, count = 0
static void my_mgr_Clear(uint8_t *self, int del) {
    uint32_t n = *(uint32_t *)(self + 40);
    in_mgr_clear++;
    if (del & 0xFF)
        for (uint32_t i = 0; i < n && i < 10; i++) {
            uint32_t q = ((uint32_t *)self)[i];
            if (!q)
                continue;
            uint32_t vt = ptr_ok(q) ? *(uint32_t *)q : 0;
            if (vt < IMG_LO || vt >= IMG_HI || (vt & 3))
                continue; // already gone
            ((uint32_t *)self)[i] = 0;
            call_guest((void *)((uint32_t *)vt)[1], q, 0, 0, 0);
        }
    in_mgr_clear--;
    *(uint32_t *)(self + 40) = 0;
}

// BGRenderQueue::AddRenderable has no bounds check: 1024 slots (+8..+0x1008), the queue's lists follow them.
static volatile int in_queue_draw;
static void my_AddRenderable(uint8_t *self, uint32_t r) {
    uint32_t n = *(uint32_t *)(self + 4);
    {
        extern SceUID uikit_main_tid(void);
        static int w;
        SceUID me = sceKernelGetThreadId();
        if ((me != uikit_main_tid() || in_queue_draw) && w++ < 10)
            l_warn("DIAG AddRenderable from thread 0x%X (main 0x%X) during draw %d, renderable vtable 0x%X", me,
                   uikit_main_tid(), in_queue_draw, ptr_ok(r) ? *(uint32_t *)r - MACHO_SLIDE : 0);
    }
    if (n >= 1024) {
        static int warned;
        if (warned++ < 5)
            l_warn("render queue %p full (%u renderables): dropped %p (vtable 0x%X)", self, n, (void *)r,
                   ptr_ok(r) ? *(uint32_t *)r - MACHO_SLIDE : 0);
        return;
    }
    *(uint32_t *)(self + 8 + 4 * n) = r;
    *(uint32_t *)(self + 4) = n + 1;
    static uint32_t maxn;
    if (n + 1 > maxn && (n + 1) % 128 == 0) {
        maxn = n + 1;
        l_info("render queue %p reached %u renderables", self, maxn);
    }
}

// BGRenderQueue: count at +4, BGRenderable* at +8 + 4*i. Renderable +12 = mpSkinnedMesh (vtable[60] LockVertexBuffer).
static void *orig_RenderQueue_Draw;
static void dump_words(const char *what, uint32_t p, int n) {
    if (!ptr_ok(p))
        return;
    uint32_t *w = (uint32_t *)p;
    char line[256];
    int o = 0;
    for (int i = 0; i < n && o < 240; i++)
        o += snprintf(line + o, sizeof(line) - o, " %08X", (unsigned)w[i]);
    l_warn("  %s %p:%s", what, (void *)p, line);
}
static void my_RenderQueue_Draw(uint8_t *self) {
    uint32_t n = *(uint32_t *)(self + 4);
    for (uint32_t i = 0; i < n && i < 4096; i++) {
        uint32_t r = *(uint32_t *)(self + 8 + 4 * i);
        if (!ptr_ok(r)) {
            static int w2;
            if (w2++ < 5)
                l_warn("render item %u/%u of queue %p is not a pointer (0x%08X)", i, n, self, r);
            continue;
        }
        uint32_t sm = *(uint32_t *)(r + 12);
        if (!sm)
            continue;
        uint32_t mesh = *(uint32_t *)(r + 4);
        uint32_t mvt = ptr_ok(mesh) ? *(uint32_t *)mesh : 0;
        if (mvt < IMG_LO || mvt >= IMG_HI) {
            static int w3;
            if (w3++ < 6) {
                l_warn("render item %u: renderable %p (vtable 0x%X) has mesh %p (vtable 0x%08X) - skinned draw skipped", i,
                       (void *)r, ptr_ok(r) ? *(uint32_t *)r - MACHO_SLIDE : 0, (void *)mesh, mvt);
                dump_words("renderable", r, 28);
            }
            *(uint32_t *)(r + 12) = 0;
            continue;
        }
        uint32_t vt = ptr_ok(sm) ? *(uint32_t *)sm : 0;
        if (vt < IMG_LO || vt >= IMG_HI || (vt & 3)) {
            static int warned;
            if (warned++ < 6) {
                l_warn("render item %u: renderable %p has a bad mpSkinnedMesh %p (vtable 0x%08X) - skipped", i,
                       (void *)r, (void *)sm, vt);
                dump_words("renderable", r, 28);
                dump_words("skinned", sm, 16);
                uint32_t rvt = *(uint32_t *)r;
                l_warn("  renderable vtable 0x%X", rvt - MACHO_SLIDE);
            }
            *(uint32_t *)(r + 12) = 0;
        }
    }
    for (uint32_t i = 0; i < n && i < 4096; i++) { // DIAG: skinned source vs destination vertex buffer sizes
        uint32_t r = *(uint32_t *)(self + 8 + 4 * i);
        if (!ptr_ok(r))
            continue;
        uint32_t sm = *(uint32_t *)(r + 12), mesh = *(uint32_t *)(r + 4);
        if (!ptr_ok(sm) || !ptr_ok(mesh) || !((uint8_t *)sm)[5])
            continue;
        uint32_t src_len = *(uint32_t *)(mesh + 32), dst_len = *(uint32_t *)(sm + 32);
        uint8_t dst_cpu = ((uint8_t *)sm)[48];
        static int w;
        if ((src_len > dst_len || w < 4) && w++ < 30)
            l_warn("DIAG skinned item %u: src mesh %p len %u, dst %p len %u cpu %d buf %p (block req %u)", i, (void *)mesh,
                   src_len, (void *)sm, dst_len, dst_cpu, (void *)*(uint32_t *)(sm + 16), 0);
    }
    in_queue_draw++;
    call_guest(orig_RenderQueue_Draw, (uint32_t)self, 0, 0, 0);
    in_queue_draw--;
}

// DIAG: BGRenderQueue::CreateSkinnedMesh(BGSmartPtr<BGIMesh> src, void *out, BMMatrix4 *joints, unsigned &len, bool)
static void *orig_CreateSkinnedMesh;
static uint32_t my_CreateSkinnedMesh(uint32_t sp, uint32_t out, uint32_t joints, uint32_t lenp, uint32_t flag) {
    uint32_t src = *(uint32_t *)sp; // BGSmartPtr passed by invisible reference (stack)
    uint32_t len_in = *(uint32_t *)lenp;
    uint32_t r = call_guest6(orig_CreateSkinnedMesh, sp, out, joints, lenp, flag & 0xFF, 0);
    uint32_t len_out = *(uint32_t *)lenp;
    static int n;
    uint32_t gtemp = MACHO_SLIDE + 0x3e6cf0;
    if (n++ < 6 || len_out > 0x40000) {
        uint32_t *m = ptr_ok(src) ? (uint32_t *)src : NULL;
        l_info("DIAG CreateSkinnedMesh(src %p vt 0x%X VB %p len %u stride %u flags 0x%X IB %p len %u type %u, out %s%p, "
               "flag %d): len %u -> %u",
               (void *)src, m ? m[0] - MACHO_SLIDE : 0, m ? (void *)m[4] : 0, m ? m[8] : 0, m ? m[9] : 0, m ? m[10] : 0,
               m ? (void *)m[5] : 0, m ? m[6] : 0, m ? m[7] : 0, out == gtemp ? "gTemp " : "", (void *)out,
               flag & 0xFF, len_in, len_out);
    }
    return r;
}

// ---------------------------------------------------------------- in-game controls
//
// Both control schemes (NBAJamArcadeControls: joystick + buttons, NBAJamTouchScreenControls: gestures) derive from
// IPhoneTouchManager. Its responders (IPhoneTouchInputResponder: joystick, buttons) are an array at +236 with the
// count at +240; each responder's rectangle (landscape game points, floats) is at +224 x, +228 y, +236 w, +240 h
// (see IPhoneTouchInputResponder::IsTouchInside). The controls object is learned from trivial getters/setters the
// game calls, replaced here (GetJoystick = ldr r0,[r0,#224]; SetCharacterController = str r1,[r0,#220]).
static uint8_t *controls_mgr, *arcade_mgr, *touch_mgr;
static volatile uint32_t joystick_seen_frame, frame_no, arcade_anim_frame, touch_anim_frame;
static void *orig_arcade_animate, *orig_touch_animate;
static uint32_t my_arcade_animate(uint8_t *self, uint32_t dt) {
    if (arcade_mgr != self)
        l_info("controls: arcade scheme active (%p)", self);
    arcade_mgr = self, arcade_anim_frame = frame_no;
    return call_guest(orig_arcade_animate, (uint32_t)self, dt, 0, 0);
}
static uint32_t my_touch_animate(uint8_t *self, uint32_t dt) {
    if (touch_mgr != self)
        l_info("controls: touch scheme active (%p)", self);
    touch_mgr = self, touch_anim_frame = frame_no;
    return call_guest(orig_touch_animate, (uint32_t)self, dt, 0, 0);
}
static uint32_t my_GetJoystick(uint8_t *self) {
    controls_mgr = self;
    joystick_seen_frame = frame_no;
    if (*(uint32_t *)self - MACHO_SLIDE == 0x39FC08)
        touch_mgr = self;
    else
        arcade_mgr = self;
    return *(uint32_t *)(self + 224);
}
static void my_SetCharacterController(uint8_t *self, uint32_t player) {
    controls_mgr = self;
    *(uint32_t *)(self + 220) = player;
}
typedef struct {
    uint8_t *obj;
    float x, y, w, h;
} responder_info;
static int get_responders(responder_info *out, int max) {
    if (!controls_mgr)
        return 0;
    uint8_t **arr = *(uint8_t ***)(controls_mgr + 236);
    int n = *(int *)(controls_mgr + 240);
    if (!arr || n <= 0 || n > 64)
        return 0;
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        uint8_t *r = arr[i];
        if (!r)
            continue;
        out[k].obj = r;
        out[k].x = *(float *)(r + 224), out[k].y = *(float *)(r + 228);
        out[k].w = *(float *)(r + 236), out[k].h = *(float *)(r + 240);
        k++;
    }
    return k;
}
static void log_controls(void) {
    static uint8_t *logged_arcade;
    if (arcade_mgr && arcade_mgr != logged_arcade) {
        logged_arcade = arcade_mgr;
        uint8_t *save = controls_mgr;
        controls_mgr = arcade_mgr;
        responder_info r[64];
        int n = get_responders(r, 64);
        l_info("controls: ARCADE manager %p (vtable 0x%X), %d responders", arcade_mgr,
               *(uint32_t *)arcade_mgr - MACHO_SLIDE, n);
        for (int i = 0; i < n; i++)
            l_info("  arcade responder %p vtable 0x%X rect %.0f,%.0f %.0fx%.0f", r[i].obj,
                   *(uint32_t *)r[i].obj - MACHO_SLIDE, r[i].x, r[i].y, r[i].w, r[i].h);
        controls_mgr = save;
    }
    static uint8_t *logged_mgr;
    static int logged_n = -1;
    responder_info r[64];
    int n = get_responders(r, 64);
    if (controls_mgr == logged_mgr && n == logged_n)
        return;
    logged_mgr = controls_mgr, logged_n = n;
    l_info("controls: manager %p (vtable 0x%X), %d responders", controls_mgr,
           controls_mgr ? *(uint32_t *)controls_mgr - MACHO_SLIDE : 0, n);
    for (int i = 0; i < n; i++)
        l_info("  responder %p vtable 0x%X rect %.0f,%.0f %.0fx%.0f", r[i].obj, *(uint32_t *)r[i].obj - MACHO_SLIDE,
               r[i].x, r[i].y, r[i].w, r[i].h);
}

// ---------------------------------------------------------------- touch-only menus

// Physical buttons that press fixed points of the screen (landscape coordinates of the game, 480x320 on
// iPhone). Fill this in once you know where the game's menu buttons are (see the Ridge Racer example).
const patch_touch_button patch_touch_buttons[] = {
    {0, 0, 0, 0}, // placeholder (no button)
};
const int patch_touch_buttons_count = 0;

// Return 0 while the buttons are used for gameplay (driving, shooting, ...).
// In a match (the controls manager polls its joystick every frame) the pad drives the on-screen controls; the
// virtual cursor is only for the menus.
static uint8_t *active_controls(void) {
    if (arcade_mgr && frame_no - arcade_anim_frame < 10)
        return arcade_mgr;
    if (touch_mgr && frame_no - touch_anim_frame < 10)
        return touch_mgr;
    return NULL;
}
static int in_match(void) { return active_controls() != NULL; }
// No virtual cursor / D-pad focus frame for this game: menus use the touch screen, matches the pad (below).
int patch_touch_buttons_active(void) { return 0; }

// Touches generated from the pad every input poll, for on-screen controls that move or that the game places at
// runtime (virtual sticks, gesture buttons): fill out[] with {id, landscape x, y}; keep an id while the finger is
// down. Typically: hook the control's constructor (macho_hook_orig) to learn where it is, then press / drag there.
// See examples/nba_elite_11/patch.c (3 LayerVStick: movement stick + 2 gesture buttons).
// In-game controls, the Ridge Racer way: the game's own input code is fed from the pad, no simulated touches.
//  - Movement: NBAJamJoystick::UpdateJoystickInput is replaced; the joystick direction it leaves at +392 (x) /
//    +396 (0) / +400 (vertical, negated) for ControlsUpdateJoystick now comes from the left stick or the d-pad.
//  - Buttons: the arcade scheme's own handlers NBAJamArcadeControls::ResponderActivated / ResponderDeactivated run
//    with its real buttons (+248 action X, +252 action Y / shot, +256 turbo), as a finger on them would, with the
//    player of the active controls copied to the arcade object (+220).
int patch_virtual_touches(const struct SceCtrlData *pad, patch_vtouch *out, int max) { return 0; }

static uint8_t *arcade_obj; // NBAJamArcadeControls of the current match (from InitializeControlsInterface)
static void *orig_arcade_init;
static uint32_t my_arcade_init(uint8_t *self) {
    arcade_obj = self;
    l_info("controls: arcade controls object %p", self);
    return call_guest(orig_arcade_init, (uint32_t)self, 0, 0, 0);
}
// Button mapping (config.txt, Ridge Racer HD style), defaults = the official gamepad layout of the later versions
// (NBAJamGamepadControls in Android 4.x / iOS 1.1.x: A pass, B steal, Y shoot, bumpers turbo) on the Vita buttons
// (A = cross, B = circle, Y = triangle). Values: button names joined with '+' (cross circle square triangle l r
// start select up down left right none). invert_y=1 flips the stick.
//   shoot = arcade button +248 (OnXInput: hold = jump, release = shot / block)
//   pass  = arcade button +252 (OnYInput: pass with the ball, shove / steal without)
//   turbo = arcade button +256;  spin = spin move / ankle breaker (shaking the iPhone in the original)
static uint32_t map_shoot = SCE_CTRL_CROSS, map_pass = SCE_CTRL_CIRCLE,
                map_turbo = SCE_CTRL_RTRIGGER | SCE_CTRL_LTRIGGER, map_spin = SCE_CTRL_SQUARE,
                map_pause = SCE_CTRL_START;
static int map_invert_y;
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
// config.txt controls block. Older builds wrote action1= / action2= (another meaning) and could leave duplicated
// blocks; the file is normalised once: other options kept, one controls block written (the user's shoot/pass/turbo/
// spin/invert_y values kept, defaults otherwise). The file is removed before rewriting (fopen "w" did not truncate).
static int is_control_key(const char *l) {
    static const char *keys[] = {"action1=", "action2=", "turbo=", "spin=", "shoot=", "pass=", "invert_y=",
                                 "turbo2=", "spin2=", "pause="};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (!strncmp(l, keys[i], strlen(keys[i])))
            return 1;
    return 0;
}
static void load_controls(void) {
    static char keep[8192];
    char line[256];
    int n = 0, blocks = 0, old = 0, junk = 0, seen = 0;
    FILE *f = fopen(DATA_PATH "config.txt", "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '=');
            if (!strncmp(line, "# controls", 10))
                blocks++;
            if (!strncmp(line, "action1=", 8) || !strncmp(line, "action2=", 8))
                old = 1;
            if (!strncmp(line, "# controls (official gamepad layout)", 36))
                old = 1; // previous default layout: replaced by the current one (user request)
            if (line[0] != '#' && line[0] != '\n' && line[0] != '\r' && !eq)
                junk = 1; // partial line left by an untruncated rewrite
            if (eq && line[0] != '#') {
                char key[32];
                int kl = eq - line < 31 ? eq - line : 31;
                memcpy(key, line, kl);
                key[kl] = 0;
                if (!strcmp(key, "shoot") && !old) map_shoot = parse_buttons(eq + 1), seen |= 1;
                else if (!strcmp(key, "pass") && !old) map_pass = parse_buttons(eq + 1), seen |= 2;
                else if (!strcmp(key, "pause")) map_pause = parse_buttons(eq + 1), seen |= 32;
                else if (!strcmp(key, "turbo") && !old) map_turbo = parse_buttons(eq + 1), seen |= 4;
                else if (!strcmp(key, "invert_y")) map_invert_y = atoi(eq + 1) != 0, seen |= 8;
                else if (!strcmp(key, "spin") && !old) map_spin = parse_buttons(eq + 1), seen |= 16;
                if (!strcmp(key, "pause") || !strcmp(key, "shoot") || !strcmp(key, "pass") || !strcmp(key, "turbo") ||
                    !strcmp(key, "spin") || !strcmp(key, "invert_y"))
                    ; // (handled above)
            }
            int control = is_control_key(line) || !strncmp(line, "# controls", 10) ||
                          !strncmp(line, "# button names", 14) || !strncmp(line, "# spin move", 11) ||
                          !strncmp(line, "# pass = ", 9) || !strncmp(line, "# Button names", 14) ||
                          !strncmp(line, "# (action1", 10) || (line[0] != '#' && !eq);
            if (!control && n + (int)strlen(line) < (int)sizeof(keep) - 1)
                n += snprintf(keep + n, sizeof(keep) - n, "%s", line);
        }
        fclose(f);
    }
    if (old || junk || blocks != 1 || seen != 63) {
        while (n > 0 && (keep[n - 1] == '\n' || keep[n - 1] == '\r'))
            keep[--n] = 0;
        remove(DATA_PATH "config.txt");
        if ((f = fopen(DATA_PATH "config.txt", "w"))) {
            char b1[96], b2[96], b3[96], b4[96];
            static const struct {
                const char *name;
                uint32_t bit;
            } nm[] = {{"cross", SCE_CTRL_CROSS},       {"circle", SCE_CTRL_CIRCLE}, {"square", SCE_CTRL_SQUARE},
                      {"triangle", SCE_CTRL_TRIANGLE}, {"l", SCE_CTRL_LTRIGGER},    {"r", SCE_CTRL_RTRIGGER},
                      {"start", SCE_CTRL_START},       {"select", SCE_CTRL_SELECT}, {"up", SCE_CTRL_UP},
                      {"down", SCE_CTRL_DOWN},         {"left", SCE_CTRL_LEFT},     {"right", SCE_CTRL_RIGHT}};
            char b5[96];
            uint32_t vals[5] = {map_shoot, map_pass, map_turbo, map_spin, map_pause};
            char *outs[5] = {b1, b2, b3, b4, b5};
            for (int k = 0; k < 5; k++) {
                int o = 0;
                outs[k][0] = 0;
                for (unsigned i = 0; i < sizeof(nm) / sizeof(nm[0]); i++)
                    if (vals[k] & nm[i].bit)
                        o += snprintf(outs[k] + o, 96 - o, "%s%s", o ? "+" : "", nm[i].name);
                if (!o)
                    snprintf(outs[k], 96, "none");
            }
            fprintf(f, "%s\n\n# controls: shoot = hold to jump, release to shoot / block; pass = pass with the ball,\n"
                       "# shove / steal without; turbo; spin = spin move (ankle breaker with turbo); pause.\n"
                       "# Button names joined with '+' (cross circle square triangle l r start select up down left right)\n"
                       "shoot=%s\npass=%s\nturbo=%s\nspin=%s\npause=%s\ninvert_y=%d\n",
                    keep, b1, b2, b3, b4, b5, map_invert_y);
            fclose(f);
            l_info("controls: config.txt controls block rewritten");
        } else
            l_warn("controls: can't rewrite config.txt (errno %d)", errno);
    }
    l_info("controls: shoot 0x%X pass 0x%X turbo 0x%X spin 0x%X pause 0x%X invert_y %d", map_shoot, map_pass,
           map_turbo, map_spin, map_pause, map_invert_y);
}
static void pad_stick(float *sx, float *sy) {
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    float x = (pad.lx - 128) / 127.0f, y = (pad.ly - 128) / 127.0f;
    if (x * x + y * y < 0.2f * 0.2f)
        x = y = 0;
    if (pad.buttons & SCE_CTRL_LEFT) x = -1;
    if (pad.buttons & SCE_CTRL_RIGHT) x = 1;
    if (pad.buttons & SCE_CTRL_UP) y = -1;
    if (pad.buttons & SCE_CTRL_DOWN) y = 1;
    float m = sqrtf(x * x + y * y);
    if (m > 1)
        x /= m, y /= m;
    *sx = x, *sy = y;
}
// BGGetHighPassFilterOutput(i): the accelerometer's high-pass output (float[3]); a magnitude above 0.09 with the
// ball does a spin move (ankle breaker with turbo): shaking the iPhone. Now 0, or a shake while "spin" is held.
static float *my_GetHighPassFilterOutput(int i) {
    static float v[3];
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    v[0] = (pad.buttons & map_spin) ? 1.0f : 0.0f;
    v[1] = v[2] = 0;
    return v;
}
static void my_UpdateJoystickInput(uint8_t *joy) {
    float x, y;
    pad_stick(&x, &y);
    *(float *)(joy + 392) = x;
    *(float *)(joy + 396) = 0;
    *(float *)(joy + 400) = map_invert_y ? y : -y;
}
// ControlsUpdateJoystick(mode, NBAJamJoystick*, KazaamPlayer*) runs every frame of a match and turns the joystick
// vector into movement; UpdateJoystickInput only runs on touch events (OnActivated / OnTouchMove), so the pad
// vector is written here, right before the game reads it.
static void *orig_ControlsUpdateJoystick;
static uint32_t my_ControlsUpdateJoystick(uint32_t mode, uint8_t *joy, uint32_t player) {
    if (ptr_ok((uint32_t)joy))
        my_UpdateJoystickInput(joy);
    return call_guest(orig_ControlsUpdateJoystick, mode, (uint32_t)joy, player, 0);
}
// START pauses: GameState_InGame::PauseGame(), what the on-screen pause button does, called from the state's own
// Update (wrapped) on a new press.
static void *orig_ingame_update;
static uint32_t my_ingame_update(uint8_t *self, uint32_t dt) {
    static uint32_t prev;
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t now = pad.buttons & map_pause;
    if (now && !prev)
        call_guest((void *)(MACHO_SLIDE + 0x1390e8 + 1), (uint32_t)self, 0, 0, 0); // GameState_InGame::PauseGame
    prev = now;
    return call_guest(orig_ingame_update, (uint32_t)self, dt, 0, 0);
}
static void pad_buttons_to_arcade(void) {
    uint8_t *mgr = active_controls();
    static uint32_t prev;
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t now = pad.buttons;
    if (!mgr || !arcade_obj) {
        prev = now;
        return;
    }
    uint32_t player = *(uint32_t *)(mgr + 220);
    if (!player) {
        prev = now;
        return;
    }
    *(uint32_t *)(arcade_obj + 220) = player;
    const struct {
        uint32_t keys;
        int off;
    } map[] = {{map_shoot, 248}, {map_pass, 252}, {map_turbo, 256}};
    void *activated = (void *)(MACHO_SLIDE + 0x81d64 + 1), *deactivated = (void *)(MACHO_SLIDE + 0x815fc + 1);
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        uint32_t resp = *(uint32_t *)(arcade_obj + map[i].off);
        int was = (prev & map[i].keys) != 0, is = (now & map[i].keys) != 0;
        if (!resp || was == is)
            continue;
        if (is)
            call_guest(activated, (uint32_t)arcade_obj, resp, 0, 0);
        else
            call_guest(deactivated, (uint32_t)arcade_obj, resp, 1, 0);
        static int logged;
        if (logged++ < 20)
            l_info("controls: %s button +%d (arcade %p, player %p, disabled flag %d)", is ? "press" : "release",
                   map[i].off, arcade_obj, (void *)player, arcade_obj[244]);
    }
    prev = now;
}

// ---------------------------------------------------------------- lifecycle

void patch_debug_state(void) {}

void patch_init(void) {
    l_info("Initializing game patches...");
    macho_hook("___PHYSFS_setError", my_PHYSFS_setError);
    load_controls();
    // Use the game's GLES 2 renderer (what iPhone 3GS+ ran; the GLES 1 "iPhone 3G" path corrupts the heap in matches)
    extern int gles_allow_es2;
    gles_allow_es2 = 1;
    fix_stripped_mesh_alloc();
    fix_vfp_vector_blocks();
    // The game sets statusBarOrientation = LandscapeRight, but its projection matrix (x -> clip y, y -> clip x, both
    // from -1) draws the portrait framebuffer as LandscapeLeft: presented as Right it was upside down.
    uikit_force_orientation(4);
    macho_hook("__ZN20BGRenderQueueManager4DrawEv", my_RenderQueueManager_Draw);
    macho_hook("__ZN13BGRenderQueue13AddRenderableEP12BGRenderable", my_AddRenderable);
    macho_hook("__ZN20BGRenderQueueManager14AddRenderQueueEP14BGIRenderQueue", my_AddRenderQueue);
    orig_rq_d0 = macho_hook_orig("__ZN13BGRenderQueueD0Ev", shim_rq_d0);
    orig_rq_d1 = macho_hook_orig("__ZN13BGRenderQueueD1Ev", shim_rq_d1);
    orig_rq2_d0 = macho_hook_orig("__ZN15BGRenderQueue2DD0Ev", shim_rq2_d0);
    orig_rq2_d1 = macho_hook_orig("__ZN15BGRenderQueue2DD1Ev", shim_rq2_d1);
    macho_hook("__ZN20BGRenderQueueManager5ClearEb", my_mgr_Clear);
    orig_RenderQueue_Draw = macho_hook_orig("__ZN13BGRenderQueue4DrawEv", my_RenderQueue_Draw);
    {
        extern void my_SetInGameControls(uint8_t *, uint32_t);
        macho_hook("__ZN9GameState17SetInGameControlsE13ControlScheme", my_SetInGameControls);
    }
    orig_ingame_update = macho_hook_orig("__ZN16GameState_InGame6UpdateEf", my_ingame_update);
    orig_arcade_init = macho_hook_orig("__ZN20NBAJamArcadeControls27InitializeControlsInterfaceEv", my_arcade_init);
    macho_hook("__ZN14NBAJamJoystick19UpdateJoystickInputEv", my_UpdateJoystickInput);
    orig_ControlsUpdateJoystick =
        macho_hook_orig("__Z22ControlsUpdateJoystick24eKazaamPlayerControlModeP14NBAJamJoystickP12KazaamPlayer",
                        my_ControlsUpdateJoystick);
    macho_hook("__Z25BGGetHighPassFilterOutputi", my_GetHighPassFilterOutput);
    extern int uikit_accelerometer_off;
    uikit_accelerometer_off = 1; // no device motion on a Vita (see my_GetHighPassFilterOutput)
    orig_arcade_animate = macho_hook_orig("__ZN20NBAJamArcadeControls7animateEi", my_arcade_animate);
    orig_touch_animate = macho_hook_orig("__ZN25NBAJamTouchScreenControls7animateEi", my_touch_animate);
    macho_hook("__ZN20NBAJamArcadeControls11GetJoystickEv", my_GetJoystick);
    macho_hook("__ZN25NBAJamTouchScreenControls11GetJoystickEv", my_GetJoystick);
    macho_hook("__ZN20NBAJamArcadeControls22SetCharacterControllerEP12KazaamPlayer", my_SetCharacterController);
    macho_hook("__ZN25NBAJamTouchScreenControls22SetCharacterControllerEP12KazaamPlayer", my_SetCharacterController);
}

// Called once per run-loop iteration (about once per game frame).
// The graphics settings object used by BGOGLES1Mesh::Init and BGRenderQueue::Draw (byte +26 = keep normals /
// lighting, +25 = skip 3D): reached through "ldr r3,[pc,#580]; add r3,pc" at 0x299ed0/0x299ed2.
static uint8_t *gfx_settings(void) {
    uint32_t lit = *(uint32_t *)(MACHO_SLIDE + 0x29a118);
    uint32_t slot = MACHO_SLIDE + 0x299ed2 + 4 + lit; // non-lazy pointer to the global
    uint32_t *gptr = *(uint32_t **)slot;
    return gptr ? (uint8_t *)*gptr : NULL;
}
// BGOGLES1Renderer::Init sets gpRenderer+26 = 0 ("no normals": BGOGLES1Mesh::Init strips them from CPU meshes)
// while BGOGLES2Renderer::Init sets it to 1. iPhone 3GS+ ran the GLES 2 renderer; this port uses GLES 1.1, and its
// no-normals path overflows the skinned meshes' CPU vertex buffers (players' skinning wrote floats over the heap:
// crash on the first frame of a match). Keep normals, as on GLES 2 (harmless with lighting off).
// (Setting +26 = 1 instead sends the GLES 1 renderer down GLES 2 paths: BGShaderManager::GetShader loops.)
// Fix: BGOGLES1Mesh::Init strips the normals into _aligned_malloc(size - count*12) (BL at 0x28e4de) but
// BGRenderQueue::Draw later copies the skinned mesh with the full GetVBLength: that BL goes through a stub that
// allocates the full size (still in sl/r10) instead. The copy loop and the stride are unchanged.
// EXPERIMENT: _aligned_malloc with 2x slack (same layout: original pointer stored just below the aligned block,
// which _aligned_free reads back).
static void *my_aligned_malloc(uint32_t n) {
    uint8_t *raw = calloc(1, n * 2 + 4096 + 64);
    if (!raw)
        return NULL;
    uintptr_t a = ((uintptr_t)raw + 4 + 15) & ~(uintptr_t)15;
    ((uint32_t *)a)[-1] = (uint32_t)raw;
    return (void *)a;
}
static void fix_stripped_mesh_alloc(void) {
    uint32_t target = MACHO_SLIDE + 0x296900 + 1; // _aligned_malloc (Thumb)
    uint16_t code[] = {
        0x4650,         // mov r0, sl  (full vertex buffer size)
        0xBF00,         // nop (align the ldr.w literal)
        0xF8DF, 0xF000, // ldr.w pc, [pc, #0]
        (uint16_t)(target & 0xFFFF), (uint16_t)(target >> 16),
    };
    void *stub = macho_alloc_thumb(code, 6);
    if (macho_patch_thumb_bl(0x28e4de, (uintptr_t)stub))
        l_info("BGOGLES1Mesh::Init: stripped CPU meshes keep a full-size buffer (stub %p)", stub);
}
static void log_gfx_settings(void) {
    static int last = -1, frames;
    uint8_t *g = gfx_settings();
    if (!g || !ptr_ok((uint32_t)g))
        return;
    int v = g[25] | (g[26] << 8);
    if (v != last || (++frames % 600) == 0) {
        l_info("DIAG gfx settings %p: +25=%d +26=%d (thread 0x%X)", g, g[25], g[26], sceKernelGetThreadId());
        last = v;
    }
}
static void log_device_props(void) {
    static int done;
    log_gfx_settings();
    if (done++ != 120) // once, a couple of seconds into the run loop
        return;
    uint8_t *dp = (uint8_t *)call_guest((void *)(MACHO_SLIDE + 0x280b50 + 1), 0, 0, 0, 0); // BGGetDeviceProperties()
    if (!dp)
        return;
    id app = (id)msg((id)objc_getClass("UIApplication"), "sharedApplication");
    id del = app ? (id)msg(app, "delegate") : NULL;
    id glv = del ? (id)msg(del, "glView") : NULL;
    l_info("delegate %p glView %p (%s)", del, glv, glv ? class_getName(object_getClass(glv)) : "-");
    l_info("deviceProps %p: orient(+40) %d angle(+48) %d scale(+52) %.2f w(+60) %d h(+64) %d", dp, *(int *)(dp + 40),
           *(int *)(dp + 48), *(float *)(dp + 52), *(int *)(dp + 60), *(int *)(dp + 64));
}
// (Setting gpRenderer+25 = 1 to skip CPU skinning hangs the game while loading the menus: not used.)
static void es2_skip_cpu_skinning(void) {
    extern int gles_api;
    uint8_t *g = gfx_settings();
    if (gles_api == 2 && g && ptr_ok((uint32_t)g) && !g[25]) {
        g[25] = 1;
        l_info("GLES 2: CPU skinning off (gpRenderer+25 = 1)");
    }
}
// Memory report (newlib heap in use / reserved, vitaGL free memory) every ~5 s.
#include <malloc.h>
#include <vitaGL.h>
static void log_memory(void) {
    static int frames;
    if (++frames % 300)
        return;
    struct mallinfo mi = mallinfo();
    l_info("MEM: heap in use %u KB of %u KB reserved | vitaGL free: RAM %u KB, CDRAM %u KB, phycont %u KB",
           (unsigned)(mi.uordblks / 1024), (unsigned)(mi.arena / 1024), (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024),
           (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_PHYCONT) / 1024));
}
// Arcade control scheme (joystick + PASS / SHOOT / TURBO buttons) instead of the touch gestures: the physical
// buttons press those on-screen buttons. GameState::mDefaultControlScheme: 0 = arcade, 1 = touch screen.
static void force_arcade_controls(void) {
    uint32_t *scheme = (uint32_t *)(MACHO_SLIDE + 0x39164c);
    if (*scheme != 0)
        *scheme = 0;
}
// GameState::SetInGameControls(scheme): global = scheme; active (+64) = scheme 1 ? touch (+56) : arcade (+60).
// The saved option selects the touch scheme at match start; always arcade here.
void my_SetInGameControls(uint8_t *gs, uint32_t scheme) {
    *(uint32_t *)(MACHO_SLIDE + 0x39164c) = 0;
    *(uint32_t *)(gs + 64) = *(uint32_t *)(gs + 60);
}
void patch_frame(void) {
    frame_no++;
    pad_buttons_to_arcade();
    force_arcade_controls();

    log_device_props();
}

// uikit.c maps the left stick / d-pad to a tilt on the accelerometer Y axis; adjust or flip it here.
// NBA JAM reads the accelerometer during matches: the template's default (device reclined ~32 degrees, left stick =
// tilt) made the player turn right all the time. Report a still device lying flat; the pad drives the controls.
void patch_accelerometer(double *x, double *y, double *z) {
    *x = 0.0;
    *y = 0.0;
    *z = -1.0;
}
