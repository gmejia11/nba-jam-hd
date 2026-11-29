/**
 * @file cpu.c
 * @brief CPU core masks for loader threads, with the optional 4th core (CapUnlocker). See cpu.h.
 */
#include "cpu.h"
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>

#include "log.h"

static int core3_ok;

static int probe_thread(SceSize args, void *argp) {
    (void)args, (void)argp;
    return 0;
}

void cpu_init(int want) {
    core3_ok = 0;
    if (!want) {
        l_info("cpu: 4th core disabled in config.txt (core3=off)");
        return;
    }
    // Without CapUnlocker the kernel rejects the affinity (illegal affinity error) and the thread is not created
    SceUID t = sceKernelCreateThread("core3_probe", probe_thread, 0x10000100, 0x1000, 0, SCE_KERNEL_CPU_MASK_SYSTEM,
                                     NULL);
    if (t < 0) {
        l_info("cpu: 4th core not available (0x%08X): install CapUnlocker under *KERNEL to use it", (unsigned)t);
        return;
    }
    int ok = sceKernelStartThread(t, 0, NULL) >= 0;
    if (ok) {
        SceUInt timeout = 1000000;
        int status;
        ok = sceKernelWaitThreadEnd(t, &status, &timeout) >= 0;
    }
    sceKernelDeleteThread(t);
    core3_ok = ok;
    l_info("cpu: 4th core %s", ok ? "AVAILABLE (CapUnlocker): background threads use cores 1-3" : "probe failed");
}

int cpu_core3(void) { return core3_ok; }

unsigned cpu_bg_mask(void) {
    return SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2 | (core3_ok ? SCE_KERNEL_CPU_MASK_SYSTEM : 0);
}

unsigned cpu_light_mask(void) { return core3_ok ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_2; }
