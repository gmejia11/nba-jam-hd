/**
 * @file patch.h
 * @brief Game-specific hooks, memory patches, and per-frame logic callbacks.
 */
#pragma once
#include "imports.h"

/**
 * @brief Initializes game-specific memory patches, trampolines, and binary hooks.
 */
void patch_init(void);

/**
 * @brief Per-frame callback invoked from the main loop for custom game logic.
 */
void patch_frame(void);

/**
 * @brief Lets the port adjust the emulated accelerometer vector (steering) before it reaches the game.
 */
void patch_accelerometer(double *x, double *y, double *z);

/**
 * @brief A physical button that "touches" a fixed point while held (menus that are touch-only on iOS).
 * Coordinates are in the game's landscape space (480x320 for iPhone games); stick: -1 = left stick up,
 * +1 = down, 0 = none.
 */
typedef struct {
    uint32_t buttons; // SCE_CTRL_* mask
    int stick;
    float lx, ly;
} patch_touch_button;
extern const patch_touch_button patch_touch_buttons[];
extern const int patch_touch_buttons_count;

/**
 * @brief Whether patch_touch_buttons apply right now (e.g. 0 while driving, when the buttons control the car).
 */
int patch_touch_buttons_active(void);

/**
 * @brief A touch the port generates this frame from the pad (virtual sticks / on-screen buttons that move).
 * id must stay the same while the finger is down (a new id = a new touch); landscape game coordinates.
 */
typedef struct {
    int id;
    float lx, ly;
} patch_vtouch;

/**
 * @brief Fills up to max touches from the pad state; returns how many. Called every input poll.
 */
struct SceCtrlData;
int patch_virtual_touches(const struct SceCtrlData *pad, patch_vtouch *out, int max);

/**
 * @brief Extra diagnostics written by the stall watchdog in debug mode (game state, ...). May be empty.
 */
void patch_debug_state(void);

void uikit_force_orientation(int o);
