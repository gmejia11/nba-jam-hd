# Example: Ridge Racer Accelerated (iOS 1.4.1)

`patch.c` is the complete game-specific file of the Ridge Racer Accelerated port, kept as a worked
example of what a real port needs. It is **not** compiled by the template.

What it shows:

- **Hooking by symbol** (`macho_hook`) to replace small game functions with C versions:
  `Service::isOS30` (OS detection that failed -> 20 fps, missing render targets), `GameTouch::isOn/isTrig`,
  `GameMgr::getHandleAngle`, `VirtualPad*::getHandleAngle/shiftTrig*` (PSP-style controls),
  `NTouch::getTrigger` (buttons acting as "any touch": skip replay / camera / title),
  `PlayerInfo::parameterInit` (different default option).
- **Reading game globals** through PIC literal pools (`pic_global`): game state, settings objects.
- **Per-frame logic** (`patch_frame`): input edges, steering ramp, forcing the frame limiter interval.
- **Configurable controls** from `config.txt` (PSP control types A-E).
- **Diagnostics** dumped by the stall watchdog (`patch_debug_state`).

The menu buttons of that port (the `patch_touch_buttons` table) were:

```c
// every selection screen inherits NSelectBase's touch regions (landscape 480x320, 64x64 each)
const patch_touch_button patch_touch_buttons[] = {
    {SCE_CTRL_UP, -1, 151, 101},                                         // up arrow   (119,69)
    {SCE_CTRL_DOWN, 1, 151, 209},                                        // down arrow (119,177)
    {SCE_CTRL_CROSS, 0, 456, 277},                                       // next       (424,245)
    {SCE_CTRL_CIRCLE | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE, 0, 40, 277}, // back       (8,245)
};
int patch_touch_buttons_active(void) { return !patch_in_race() || patch_race_paused(); }
```

The coordinates were found by listing every `NRegion::setBox(x, y, w, h)` call site with
`tools/annotate_vita.py` and matching them with screenshots.
