/**
 * @file main.c
 * @brief Application entry point and runtime bootstrap for the PS Vita iOS loader.
 */
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/power.h>
#include <psp2/system_param.h>
#include <stdio.h>
#include <string.h>

#include "darwin.h"
#include "gles.h"
#include "hle.h"
#include "input.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"
#include "patch.h"

// Guest heap. Keep it close to what the game needs (patch.c can log mallinfo()): the rest of the RAM goes to vitaGL
// (textures, buffers). NBA JAM uses ~75 MB in a match; with 256 MB reserved vitaGL ran short on the console (GPU
// crash, the Vita powers off). Raise it only if guest malloc fails.
int _newlib_heap_size_user = 144 * 1024 * 1024;
// Guest main thread requires substantial stack headroom (4 MB)
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;

// Rotating log files: log_001.log .. log_005.log (the oldest is overwritten; older numbering is removed)
#define LOG_KEEP 5
static int next_log_number(void) {
    sceIoMkdir(DATA_PATH, 0777);
    sceIoMkdir(LOGS_PATH, 0777);
    int last = 0, n;
    uint64_t newest = 0;
    SceUID d = sceIoDopen(LOGS_PATH);
    SceIoDirent e;
    while (d >= 0 && sceIoDread(d, &e) > 0) {
        const SceDateTime *t = &e.d_stat.st_mtime;
        uint64_t key = (uint64_t)t->year << 48 | (uint64_t)t->month << 40 | (uint64_t)t->day << 32 |
                       (uint64_t)t->hour << 24 | t->minute << 16 | t->second << 8 | t->microsecond / 10000;
        if (sscanf(e.d_name, "log_%3d.log", &n) == 1 && n > LOG_KEEP) {
            char old[sizeof(LOGS_PATH) + sizeof(e.d_name)];
            snprintf(old, sizeof(old), LOGS_PATH "%s", e.d_name);
            sceIoRemove(old);
            continue;
        }
        if (sscanf(e.d_name, "log_%3d.log", &n) == 1 && n >= 1 && n <= LOG_KEEP && key >= newest) {
            newest = key;
            last = n;
        }
    }
    if (d >= 0)
        sceIoDclose(d);
    return (last % LOG_KEEP) + 1;
}

int main(int argc, char *argv[]) {
    // Standard PS Vita overclock for optimal emulation frame pacing
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    // Cores: guest threads (loading, streaming, network, GCD) run on cores 1-2 and the audio mixer on core 2
    // (darwin.c, audio.c), out of the main thread's way. The main thread itself stays free to use any core: pinning
    // it to core 0 alone made it slower on the console (52-55 -> 50-52 fps in NBA JAM).

    // Prepare save data and logs directories
    sceIoMkdir(DATA_PATH, 0777);
    sceIoMkdir(DOCS_PATH, 0777);
    char log_path[128];
    snprintf(log_path, sizeof(log_path), LOGS_PATH "log_%03d.log", next_log_number());
    log_open(log_path);
    l_info("=== iOS Mach-O Loader for PS Vita Initializing ===");

    // Verify ShaRKBR33D runtime availability
    if (sceIoGetstat("ur0:/data/libshacccg.suprx", &(SceIoStat){0}) < 0 &&
        sceIoGetstat("ur0:/data/external/libshacccg.suprx", &(SceIoStat){0}) < 0) {
        fatal_error("Missing libshacccg.suprx (install it via ShaRKBR33D on console).");
    }

    // Initialize AppUtil and system common dialogs
    SceAppUtilInitParam init;
    SceAppUtilBootParam boot;
    memset(&init, 0, sizeof(init));
    memset(&boot, 0, sizeof(boot));
    sceAppUtilInit(&init, &boot);

    SceCommonDialogConfigParam dlg;
    sceCommonDialogConfigParamInit(&dlg);
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, (int *)&dlg.language);
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, (int *)&dlg.enterButtonAssign);
    sceCommonDialogSetConfigParam(&dlg);

    // Initialize subsystems (the movie decoder's CDRAM must be reserved before vitaGL takes the rest)
    extern void movie_reserve_memory(void);
    movie_reserve_memory();
    gles_init();
    darwin_init();
    input_init();

    // Host Objective-C classes must exist before the guest binds _OBJC_CLASS_$_* imports
    objc_register_host_classes(foundation_classes);
    objc_register_host_classes(uikit_classes);
    objc_register_host_classes(text_classes);
    objc_register_host_classes(cg_classes);
    extern const host_class_def gcd_classes[];
    objc_register_host_classes(gcd_classes);
    objc_rt_init_host();
    extern void gcd_init_classes(void);
    gcd_init_classes();
    foundation_init();

    // Load guest Mach-O executable
    // Note: Executable is loaded from inside bundle game_app/
    // or custom filename configured in patch.c / CMakeLists
    l_info("Loading primary Mach-O executable...");
    int res = macho_load(BUNDLE_PATH GAME_EXECUTABLE, DATA_PATH "rebase.bin");
    if (res < 0) {
        // Fallback error if game binary cannot be accessed
        fatal_error("Failed to load Mach-O executable at %s", BUNDLE_PATH GAME_EXECUTABLE);
    }

    // Register guest Objective-C classes, unique selectors
    uint32_t ncls = 0, nsel = 0;
    uintptr_t classlist = macho_section("__objc_classlist", &ncls);
    uintptr_t selrefs = macho_section("__objc_selrefs", &nsel);
    objc_rt_init_guest(classlist, ncls / 4, selrefs, nsel / 4);
    uint32_t ncat = 0;
    uintptr_t catlist = macho_section("__objc_catlist", &ncat);
    if (catlist)
        objc_rt_attach_categories(catlist, ncat / 4);

    // Initialize game-specific hooks and memory patches
    libcxx_init(); // libc++ vtables / typeinfo (needs the thunk arena)
    patch_init();
    extern void profiler_start(void);
    profiler_start(); // DATA_PATH "profile.txt" + CapUnlocker: sampling profile of the main thread (profiler.c)

    // Execute C/C++ static constructors (__mod_init_func)
    macho_run_inits();

    // Locate entry point
    uintptr_t entry = macho_sym("_main");
    if (!entry)
        entry = macho_sym("_SDL_main");
    if (!entry)
        entry = macho_sym("_startClet");
    if (!entry)
        entry = macho_entry(); // LC_MAIN

    if (entry) {
        l_info("Jumping to guest entry point at 0x%08X (Mach-O offset 0x%08X)",
               (unsigned)entry, (unsigned)(entry - MACHO_SLIDE));
        call_guest((void *)entry, 0, 0, 0, 0);
    } else {
        l_warn("Neither '_main' nor '_startClet' found; entering default event loop...");
    }

    // UIApplicationMain never returns; reaching this point means main() exited.
    fatal_error("guest main() returned");

    return 0;
}
