/**
 * @file patch.c
 * @brief Ridge Racer Accelerated specific hooks.
 */
#include <math.h>
#include <stdint.h>
#include <psp2/ctrl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "hle.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "patch.h"

const import_entry patch_imports[] = {
    {"_patch_placeholder_", 0, 0},
};
const int patch_imports_count = sizeof(patch_imports) / sizeof(patch_imports[0]);

static uint8_t button_trig; // Cross / Circle pressed this frame (see rr_getTrigger)

// Service::isMultiSampleValid(): the MSAA path renders into a second framebuffer and resolves with
// glResolveMultisampleFramebufferAPPLE, which we don't emulate -> always use the single-sample path.
static int rr_isMultiSampleValid(void) { return 0; }

// Service::isOS30() probes an iOS 3.0-only class with NSClassFromString(); we don't have it, so the game
// believed it ran on iPhone OS 2.x. That made Var::isOldOS() and Var::isSlowMachine() true:
//  - 20 fps cap (Var::var[8] = 3) -- and the race logic is fixed-step per frame, so also 2/3 speed;
//  - RenderBufferMgr::init skipped its three 128x128 FBOs, so the car reflection (EnvMap, texture unit 1,
//    GL_ADD) was rendered into the screen and sampled a non-existent texture (blue / black cars).
static int rr_isOS30(void) { return 1; }
static uint32_t *var_obj;

// ---- diagnostics
static volatile uint8_t *jaiv_removed;
static volatile uint8_t *rescollect, *resource;
static int isremoved_calls; // (IsRemovedWaitAnimation is no longer hooked)

// Resolve "ldr rX,[pc,#lit]; add rX,pc; ldr rX,[rX]" (non-lazy pointer slot) -> address of the global.
static uint32_t *pic_global(uint32_t lit_addr, uint32_t add_pc_addr) {
    uint32_t off = *(uint32_t *)(MACHO_SLIDE + lit_addr);
    uint32_t slot = MACHO_SLIDE + add_pc_addr + 4 + off;
    return *(uint32_t **)slot;
}

// True while GameMgr runs the race (GameCanvas state 9, Game substate 4).
int patch_in_race(void) {
    uint32_t *canvas_state = pic_global(0x10828, 0x107b0);
    uint32_t *game_pp = pic_global(0x1082c, 0x107ee);
    uint32_t *game = game_pp ? (uint32_t *)*game_pp : NULL;
    return canvas_state && *canvas_state == 9 && game && game[0] == 4;
}

int patch_race_paused(void) {
    static uint8_t *pause;
    if (!pause)
        pause = (uint8_t *)macho_sym("__ZN7GameMgr5pauseE");
    return pause && *pause;
}

// GameTouch::setType: control types 1..3 put the brake button bottom-right (brakeTbl[0]), else bottom-left.
int patch_brake_on_right(void) {
    static uint32_t *gt_p;
    if (!gt_p)
        gt_p = (uint32_t *)macho_sym("__ZN7GameMgr9gameTouchE");
    uint8_t *gt = gt_p ? (uint8_t *)*gt_p : NULL;
    if (!gt)
        return 0;
    int type = *(int *)(gt + 580);
    return type >= 1 && type <= 3;
}

// ---------------------------------------------------------------- PSP-style controls
// The race engine is the PSP one (RacePSP::CPlayerInputProxy::Do). On iOS it reads its pedals and buttons
// from GameTouch cells (isOn / isTrig) and the steering from GameMgr::handleAngle (-1..1, computed from the
// accelerometer by GameMgr::getHandleAngle). We feed those directly from the Vita pad.
enum { CELL_ACCEL, CELL_BRAKE, CELL_SHIFT_UP, CELL_SHIFT_DOWN, CELL_NITRO, CELL_CAMERA, CELL_PAUSE, NCELLS };
// The five control types of PSP Ridge Racer (config.txt "controls=A".."E", default A); single actions can
// still be overridden with accelerate=, brake=, nitro=, camera=, shift_up=, shift_down=, pause= (buttons
// joined with '+', e.g. "accelerate=cross+r"). Cell order: accel, brake, shift up, shift down, nitro, camera,
// pause.
#define X_ SCE_CTRL_CROSS
#define O_ SCE_CTRL_CIRCLE
#define SQ SCE_CTRL_SQUARE
#define TR SCE_CTRL_TRIANGLE
#define L1 SCE_CTRL_LTRIGGER
#define R1 SCE_CTRL_RTRIGGER
#define ST SCE_CTRL_START
static const uint32_t control_types[5][NCELLS] = {
    /* A */ {X_, SQ, TR, O_, R1, L1, ST},
    /* B */ {X_, SQ, R1, L1, O_, TR, ST},
    /* C */ {X_, O_, R1, L1, SQ, TR, ST},
    /* D */ {O_, X_, R1, L1, SQ, TR, ST},
    /* E */ {R1, L1, TR, O_, X_, SQ, ST},
};
#undef X_
#undef O_
#undef SQ
#undef TR
#undef L1
#undef R1
#undef ST
static uint32_t cell_buttons[NCELLS] = {SCE_CTRL_CROSS,    SCE_CTRL_SQUARE,   SCE_CTRL_TRIANGLE, SCE_CTRL_CIRCLE,
                                        SCE_CTRL_RTRIGGER, SCE_CTRL_LTRIGGER, SCE_CTRL_START};
static const char *cell_keys[NCELLS] = {"accelerate", "brake", "shift_up", "shift_down", "nitro", "camera", "pause"};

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

// Reads the control mapping from config.txt: the preset (controls=A|B) first, then single overrides.
static void load_controls(void) {
    FILE *f = fopen(DATA_PATH "config.txt", "r");
    if (!f)
        return;
    char line[128];
    uint32_t over[NCELLS];
    int has_over[NCELLS] = {0};
    int type = 0; // A
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#')
            continue;
        *eq = 0;
        if (!strcmp(line, "controls")) {
            char *v = eq + 1;
            while (*v == ' ')
                v++;
            int t = (*v | 0x20) - 'a';
            type = t >= 0 && t < 5 ? t : 0;
        }
        for (int i = 0; i < NCELLS; i++)
            if (!strcmp(line, cell_keys[i])) {
                over[i] = parse_buttons(eq + 1);
                has_over[i] = 1;
            }
    }
    fclose(f);
    memcpy(cell_buttons, control_types[type], sizeof(cell_buttons));
    for (int i = 0; i < NCELLS; i++)
        if (has_over[i])
            cell_buttons[i] = over[i];
    l_info("controls: PSP type %c%s", 'A' + type,
           memcmp(cell_buttons, control_types[type], sizeof(cell_buttons)) ? " (with overrides)" : "");
}
static uint8_t cell_held[NCELLS], cell_trig[NCELLS];
static float steer_input; // -1 (left) .. +1 (right)
static int race_active, auto_accel;
static float *handle_angle;

static uint32_t *race_settings(void) {
    uint32_t *pp = pic_global(0x28bf8, 0x289e6); // the settings object read by CPlayerInputProxy::Do
    return pp ? (uint32_t *)*pp : NULL;
}

static int rr_isOn(uint8_t *gt, int i) {
    int v = gt[i * 64 + 45];
    if (race_active && i < NCELLS) {
        if (i == CELL_ACCEL && auto_accel)
            return v || !cell_held[i]; // auto-accelerate setting: touching cell 0 lifts -> lift unless X held
        v |= cell_held[i];
    }
    return v;
}
static int rr_isTrig(uint8_t *gt, int i) {
    int v = gt[i * 64 + 44];
    if (race_active && i < NCELLS)
        v |= cell_trig[i];
    return v;
}
static int rr_isActive(uint8_t *gt, int i) { // HUD highlight
    uint8_t *c = gt + i * 64;
    int v = c[0] && *(uint32_t *)(c + 56) ? c[1] : 0;
    if (race_active && i < NCELLS && c[0] && cell_held[i])
        v = 1;
    return v;
}
// Replaces GameMgr::getHandleAngle(): steering straight from the stick / d-pad.
static void rr_getHandleAngle(void) {
    if (handle_angle)
        *handle_angle = -steer_input; // the engine uses negative angles for "right"
}

// Control types 2/3 (menu options 3/4): steering and gear shifts come from the on-screen virtual pad
// (VirtualPadAnalog / VirtualPadDigital). CPlayerInputProxy uses getHandleAngle() * 200 there (no sign flip).
SOFTFP static float rr_vpadAnalogAngle(uint8_t *vp) {
    if (steer_input != 0)
        return steer_input;
    float v = *(int32_t *)(vp + 12) / 45.0f; // original: touch offset / 45, clamped
    return v < -1 ? -1 : v > 1 ? 1 : v;
}
SOFTFP static float rr_vpadDigitalAngle(uint8_t *vp) {
    if (steer_input != 0)
        return steer_input;
    int v = *(int32_t *)(vp + 12);
    return v < -1 ? -1.0f : v > 1 ? 1.0f : (float)v;
}
static int rr_vpadShiftU(uint8_t *vp) { return (*(uint32_t *)(vp + 20) >> 1 & 1) | cell_trig[CELL_SHIFT_UP]; }
static int rr_vpadShiftD(uint8_t *vp) { return (*(uint32_t *)(vp + 20) & 1) | cell_trig[CELL_SHIFT_DOWN]; }

// PlayerInfo::parameterInit(): same defaults, except control type 3 (menu option 4, steer the car with
// the d-pad / stick) instead of 0 (tilt), which makes no sense on a Vita.
static void rr_parameterInit(uint32_t *pi) {
    pi[0] = 2, pi[1] = 1, pi[2] = 0, pi[3] = 0;
    ((float *)pi)[4] = ((float *)pi)[5] = ((float *)pi)[6] = 1.0f;
    pi[7] = 3; // control type
    pi[8] = 0;
}

// Called once per run-loop iteration (= one game frame).
void patch_frame(void) {
    {
        static uint32_t prev = ~0u;
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t b = pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE);
        button_trig = (b & ~prev) != 0; // new press this frame (a held button doesn't repeat)
        prev = b;
    }
    if (var_obj && var_obj[2] > 2)
        var_obj[2] = 2; // 30 fps frame limiter (see var_obj)
    int now = patch_in_race();
    static int was_in_race;
    if (now && !was_in_race) {
        uint32_t *st = race_settings();
        auto_accel = st ? st[2] != 0 : 0;
        l_info("PSP controls: race start (auto-accel setting=%d, control type=%d)", st ? (int)st[2] : -1,
               st ? (int)st[7] : -1);
    }
    was_in_race = now;
    race_active = now && !patch_race_paused();
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    for (int i = 0; i < NCELLS; i++) {
        uint8_t h = (pad.buttons & cell_buttons[i]) != 0;
        cell_trig[i] = h && !cell_held[i];
        cell_held[i] = h;
    }
    // Steering: analog stick with dead zone; d-pad ramps like a digital PSP pad.
    float sx = (pad.lx - 128) / 127.0f;
    float dz = 0.15f;
    if (fabsf(sx) < dz)
        sx = 0;
    else
        sx = (sx - copysignf(dz, sx)) / (1.0f - dz);
    sx = sx > 1 ? 1 : sx < -1 ? -1 : sx;
    int dl = pad.buttons & SCE_CTRL_LEFT, dr = pad.buttons & SCE_CTRL_RIGHT;
    if (dl || dr) {
        float target = dr ? 1.0f : -1.0f, step = 0.12f;
        if (steer_input * target < 0)
            step = 0.25f; // quick counter-steer
        steer_input += steer_input < target ? step : -step;
        if (fabsf(steer_input - target) < step)
            steer_input = target;
    } else if (sx != 0) {
        steer_input = sx;
    } else {
        float step = 0.2f; // return to center
        steer_input = fabsf(steer_input) <= step ? 0 : steer_input - copysignf(step, steer_input);
    }
}

// NTouch::getTrigger(): "any new touch" -- used by the replay (ReplayDo: a touch ends it), the race's opening
// camera (CamCtrl::ExecOpenning: a touch skips it) and the title screen. Same logic as the original, plus
// Cross / Circle presses, so all three work with buttons (START is left out: it opens the pause menu).
static uint8_t ***ntouch_touch;
static int rr_getTrigger(void) {
    uint8_t **h = ntouch_touch ? *ntouch_touch : NULL;
    for (int i = 0; h && i < 3; i++)
        if (h[i] && h[i][0] && h[i][1])
            return 1;
    return button_trig;
}

// Logged by the stall watchdog when no frame is presented for 3 s.
void patch_debug_state(void) {
    uint32_t *canvas_state = pic_global(0x10828, 0x107b0); // GameCanvas global state (3/7/9 paint)
    uint32_t *game_pp = pic_global(0x1082c, 0x107ee);      // Game *
    uint32_t *game = game_pp ? (uint32_t *)*game_pp : NULL;
    l_warn("DBG canvas_state=%d game=%p substate=%d gm_result=%d", canvas_state ? (int)*canvas_state : -1, game,
           game ? (int)game[0] : -1, game ? (int)game[1] : -1);
    static uint32_t *job_p, *gdata, *seq_p, *gstat_p;
    if (!job_p) {
        job_p = (uint32_t *)macho_sym("__ZN6System14g_pjobMainLoopE");
        gdata = (uint32_t *)macho_sym("__ZN6System8GameDataE");
        seq_p = (uint32_t *)macho_sym("__ZN8Sequence13pRaceSequenceE");
        gstat_p = (uint32_t *)macho_sym("__ZN10GameStatus10gameStatusE");
    }
#define U(x) ((x) ? (uint32_t)(x) - MACHO_SLIDE : 0)
    uint32_t *job = (uint32_t *)*job_p, *seq = (uint32_t *)*seq_p, *gs = (uint32_t *)*gstat_p;
    if (job) {
        uint32_t *gm = (uint32_t *)job[4];
        uint32_t *mj = gm ? (uint32_t *)gm[3] : NULL;
        l_warn("DBG mainloop vt=%x cnt=%d gm=%p vt=%x cur=%d next=%d mj=%p", U(job[0]), job[1], gm, gm ? U(gm[0]) : 0,
               gm ? gm[1] : -1, gm ? gm[2] : -1, mj);
        if (mj)
            l_warn("DBG modejob vt=%x b60=%d mode=%d f68=%d rd=%d wr=%d q=[%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d]",
                   U(mj[0]), ((uint8_t *)mj)[60], mj[16], mj[17], mj[34], mj[35], mj[18], mj[19], mj[20], mj[21], mj[22],
                   mj[23], mj[24], mj[25], mj[26], mj[27], mj[28], mj[29], mj[30], mj[31], mj[32], mj[33]);
    }
    l_warn("DBG GameData kind=%d fn=%x f312=%d | seq vt=%x", gdata[0], U(gdata[77]), gdata[78], seq ? U(seq[0]) : 0);
    if (gs)
        l_warn("DBG GameStatus [%d %d %d %d %d %d %d %d]", gs[0], gs[1], gs[2], gs[3], gs[4], gs[5], gs[6], gs[7]);
    if (rescollect)
        l_warn("DBG ResCollect: count=%d idx=%d state=%d | Resource loaded=%d err=%d | jaiv_removed=%d isRemoved calls=%d",
               *(int *)(rescollect + 384), *(int *)(rescollect + 392), *(int *)(rescollect + 396), resource[155],
               *(int *)(resource + 156), *jaiv_removed, isremoved_calls);
}

void patch_init(void) {
    l_info("Initializing Ridge Racer Accelerated patches...");
    load_controls();
    macho_hook("__ZN7Service18isMultiSampleValidEv", rr_isMultiSampleValid);
    var_obj = (uint32_t *)macho_sym("__ZN3Var3varE");
    macho_hook("__ZN7Service6isOS30Ev", rr_isOS30); // must be hooked before mod_init (Var::Var calls it)
    handle_angle = (float *)macho_sym("__ZN7GameMgr11handleAngleE");
    macho_hook("__ZN9GameTouch4isOnEi", rr_isOn);
    macho_hook("__ZN9GameTouch6isTrigEi", rr_isTrig);
    macho_hook("__ZN9GameTouch8isActiveEi", rr_isActive);
    macho_hook("__ZN7GameMgr14getHandleAngleEv", rr_getHandleAngle);
    ntouch_touch = (uint8_t ***)macho_sym("__ZN6NTouch5touchE");
    macho_hook("__ZN6NTouch10getTriggerEv", rr_getTrigger);
    macho_hook("__ZN16VirtualPadAnalog14getHandleAngleEv", rr_vpadAnalogAngle);
    macho_hook("__ZN17VirtualPadDigital14getHandleAngleEv", rr_vpadDigitalAngle);
    macho_hook("__ZN16VirtualPadAnalog10shiftTrigUEv", rr_vpadShiftU);
    macho_hook("__ZN16VirtualPadAnalog10shiftTrigDEv", rr_vpadShiftD);
    macho_hook("__ZN17VirtualPadDigital10shiftTrigUEv", rr_vpadShiftU);
    macho_hook("__ZN17VirtualPadDigital10shiftTrigDEv", rr_vpadShiftD);
    macho_hook("__ZN10PlayerInfo13parameterInitEv", rr_parameterInit);
    jaiv_removed = (uint8_t *)macho_sym("_g_jaiv_removed");
    rescollect = (uint8_t *)macho_sym("_globalResCollect");
    resource = (uint8_t *)macho_sym("_globalResource");
    l_info("DBG syms: jaiv_removed=%p rescollect=%p resource=%p", jaiv_removed, rescollect, resource);
}


// Steering: uikit.c maps the left stick / d-pad to a tilt on the accelerometer Y axis.
// Flip the sign here if steering turns out to be inverted on the console.
void patch_accelerometer(double *x, double *y, double *z) {}
