/**
 * @file cpu.h
 * @brief CPU core masks for loader threads, with the optional 4th core (CapUnlocker).
 */
#pragma once

// Probes the 4th core (SCE_KERNEL_CPU_MASK_SYSTEM). Games may only use it with the CapUnlocker kernel plugin
// (github.com/GrapheneCt/CapUnlocker, under *KERNEL): without it creating a thread there fails and nothing changes.
// want = 0 (config.txt core3=off) skips the probe. Call once, before any loader thread starts.
void cpu_init(int want);
int cpu_core3(void);
// Background work (guest threads, GCD worker, audio decoding): cores 1-2, plus core 3 when available
unsigned cpu_bg_mask(void);
// Light periodic work kept off the game's cores (vitaGL garbage collector, watchdog, file prefetch):
// core 3 when available, core 2 otherwise
unsigned cpu_light_mask(void);
