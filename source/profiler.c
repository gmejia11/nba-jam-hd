/**
 * @file profiler.c
 * @brief Sampling profiler of the main thread (needs CapUnlocker: ThreadMgrForVM functions + the 4th core).
 * @details Enabled by DATA_PATH "profile.txt" (any content). A thread on core 3 suspends the main thread about
 *          1000 times a second, reads its registers (sceKernelGetThreadContextForVM, the Mono/PSM "stop the world"
 *          API that CapUnlocker unlocks for homebrew), resumes it and counts the PC. Every 15 s the log gets
 *          "PROFILE" lines: share of samples in guest code / loader+vitaGL (eboot) / system modules, and the hottest
 *          addresses (guest ones unslid, as in the disassembly; eboot ones relative to main(), see below).
 *          The register layout is not documented: the first sample is dumped raw, and the PC is the word that
 *          most often points into code (detected over the first 200 samples).
 *          Costs a few % of the main thread while on: delete profile.txt for normal play.
 */
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "log.h"
#include "macho.h"

int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
int _sceKernelGetThreadContextForVM(SceUID thid, void *cpu_regs, void *vfp_regs);
extern int main(int argc, char *argv[]);
extern char __executable_start[] __attribute__((weak));
extern char _etext[] __attribute__((weak));

#define REGW 64 // words of the register buffer examined
#define BUCKETS 4096
static SceUID prof_target;
static uint32_t eboot_lo, eboot_hi, guest_lo, guest_hi;

static int in_code(uint32_t v) { return (v >= guest_lo && v < guest_hi) || (v >= eboot_lo && v < eboot_hi); }

static struct {
    uint32_t addr, n;
} tab[BUCKETS];
static uint32_t n_guest, n_eboot, n_other, n_total, n_fail;
static void count(uint32_t pc) {
    pc &= ~0xFu; // 16-byte granularity
    uint32_t h = (pc * 2654435761u) >> 20;
    for (int i = 0; i < BUCKETS; i++) {
        uint32_t k = (h + i) & (BUCKETS - 1);
        if (tab[k].addr == pc) {
            tab[k].n++;
            return;
        }
        if (!tab[k].n) {
            tab[k].addr = pc, tab[k].n = 1;
            return;
        }
    }
}
static void report(void) {
    if (!n_total)
        return;
    l_info("PROFILE: %u samples (%u failed): guest %.1f%%, eboot (loader + vitaGL) %.1f%%, other %.1f%% | main() at "
           "0x%08X (eboot addresses below are main()-relative: nm build/nbajamhd.velf | grep ' main$')",
           n_total, n_fail, 100.0 * n_guest / n_total, 100.0 * n_eboot / n_total, 100.0 * n_other / n_total,
           (unsigned)(uintptr_t)main);
    for (int top = 0; top < 50; top++) {
        int best = -1;
        for (int i = 0; i < BUCKETS; i++)
            if (tab[i].n && (best < 0 || tab[i].n > tab[best].n))
                best = i;
        if (best < 0 || tab[best].n * 1000 < n_total) // below 0.1%
            break;
        uint32_t a = tab[best].addr;
        if (a >= guest_lo && a < guest_hi)
            l_info("PROFILE %5.2f%% guest 0x%06X", 100.0 * tab[best].n / n_total, (unsigned)(a - MACHO_SLIDE));
        else if (a >= eboot_lo && a < eboot_hi)
            l_info("PROFILE %5.2f%% eboot main%+d", 100.0 * tab[best].n / n_total,
                   (int)(a - (uint32_t)(uintptr_t)main));
        else
            l_info("PROFILE %5.2f%% other 0x%08X", 100.0 * tab[best].n / n_total, (unsigned)a);
        tab[best].n = 0; // consumed: the table restarts for the next period
    }
    memset(tab, 0, sizeof(tab));
    n_guest = n_eboot = n_other = n_total = n_fail = 0;
}

static int prof_thread(SceSize args, void *argp) {
    static uint32_t cpu[REGW * 4], vfp[1024];
    int pc_idx = -1, hits[REGW] = {0}, learn = 0;
    uint64_t next_report = sceKernelGetProcessTimeWide() + 15000000;
    for (;;) {
        sceKernelDelayThread(1000);
        int sr = sceKernelSuspendThreadForVM(prof_target);
        if (sr < 0) {
            if (n_fail++ == 0)
                l_warn("PROFILE: sceKernelSuspendThreadForVM(0x%08X) failed 0x%08X", (unsigned)prof_target,
                       (unsigned)sr);
            if (n_fail == 5000) {
                l_warn("PROFILE: giving up (suspend keeps failing)");
                return 0;
            }
            continue;
        }
        memset(cpu, 0, sizeof(cpu));
        int r = _sceKernelGetThreadContextForVM(prof_target, cpu, vfp);
        sceKernelResumeThreadForVM(prof_target);
        if (r < 0) {
            if (n_fail++ == 0)
                l_warn("PROFILE: sceKernelGetThreadContextForVM failed 0x%08X", (unsigned)r);
            continue;
        }
        if (pc_idx < 0) {
            if (learn == 0) {
                for (int i = 0; i < 32; i += 8)
                    l_info("PROFILE raw[%2d..]: %08X %08X %08X %08X %08X %08X %08X %08X", i, cpu[i], cpu[i + 1],
                           cpu[i + 2], cpu[i + 3], cpu[i + 4], cpu[i + 5], cpu[i + 6], cpu[i + 7]);
            }
            // PC: points into code in (almost) every sample; LR also does, but PC is even far less often... keep the
            // candidate with the most hits, ties to the higher index (layouts put pc after lr)
            for (int i = 0; i < REGW; i++)
                hits[i] += in_code(cpu[i]);
            if (++learn == 200) {
                for (int i = 0; i < REGW; i++)
                    if (pc_idx < 0 || hits[i] >= hits[pc_idx])
                        pc_idx = i;
                l_info("PROFILE: PC is register word %d (%d / 200 samples in code)", pc_idx, hits[pc_idx]);
            }
            continue;
        }
        uint32_t pc = cpu[pc_idx];
        n_total++;
        if (pc >= guest_lo && pc < guest_hi)
            n_guest++;
        else if (pc >= eboot_lo && pc < eboot_hi)
            n_eboot++;
        else
            n_other++;
        count(pc);
        if (sceKernelGetProcessTimeWide() >= next_report) {
            report();
            next_report = sceKernelGetProcessTimeWide() + 15000000;
        }
    }
    return 0;
}

void profiler_start(void) {
    SceIoStat st;
    if (sceIoGetstat(DATA_PATH "profile.txt", &st) < 0)
        return;
    if (!cpu_core3()) {
        l_info("PROFILE: profile.txt present but CapUnlocker is not active (needed for ForVM thread functions)");
        return;
    }
    prof_target = sceKernelGetThreadId();
    guest_lo = MACHO_SLIDE + 0x4000, guest_hi = MACHO_SLIDE + 0x438000; // NBA JAM __TEXT (game-agnostic enough)
    eboot_lo = __executable_start ? (uint32_t)(uintptr_t)__executable_start : 0x81000000;
    eboot_hi = _etext ? (uint32_t)(uintptr_t)_etext : eboot_lo + 0x01000000;
    SceUID t = sceKernelCreateThread("profiler", prof_thread, 0x10000100 - 20, 0x4000, 0, cpu_light_mask(), NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) {
        l_warn("PROFILE: thread not started (0x%08X)", (unsigned)t);
        return;
    }
    l_info("PROFILE: sampling main thread 0x%08X (guest 0x%08X-0x%08X, eboot 0x%08X-0x%08X)", (unsigned)prof_target,
           guest_lo, guest_hi, eboot_lo, eboot_hi);
}
