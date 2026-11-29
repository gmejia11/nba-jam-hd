/**
 * @file macho.h
 * @brief 32-bit Mach-O executable loader and runtime relocator for PS Vita.
 */
#pragma once
#include <stdint.h>

/**
 * @brief Fixed virtual address offset where 32-bit iOS Mach-O binaries are loaded on PS Vita.
 * @details The original iOS executable is typically linked at base 0x1000.
 *          It is loaded shifted to an unused Vita user memory space:
 *          runtime_addr = original_addr + MACHO_SLIDE.
 *          Crash PC addresses: subtract the slide printed in the log ("image slide").
 */
extern uintptr_t macho_slide;
#define MACHO_SLIDE macho_slide

/**
 * @brief Loads a Mach-O executable, allocates memory blocks, and applies rebases.
 * @param[in] bin_path Path to Mach-O binary (thin or fat ARMv6/v7).
 * @param[in] rebase_path Path to offline rebase relocation table (rebase.bin).
 * @return 0 on success, negative error code on failure.
 */
int macho_load(const char *bin_path, const char *rebase_path);

/**
 * @brief Executes static C/C++ global constructors (__mod_init_func section).
 */
void macho_run_inits(void);

/**
 * @brief Runtime address and size of a section of the loaded image (by section name, e.g. "__objc_selrefs").
 * @return 0 if not present.
 */
uintptr_t macho_section(const char *name, uint32_t *size);

/**
 * @brief Creates an executable thunk that calls native function fn through ml_align_call.
 */
uintptr_t macho_native_thunk(void *fn);

/**
 * @brief Resolves the runtime memory address of a guest Mach-O symbol.
 * @param[in] name Mach-O symbol name (including leading '_' if present).
 * @return Runtime address (with Thumb bit 0 set if applicable), or 0 if not found.
 */
uintptr_t macho_sym(const char *name); // also "@0x<unslid address | thumb bit>" (stripped games)
/** main() from LC_MAIN (stripped iOS 6+ executables have no _main symbol), 0 if absent. */
uintptr_t macho_entry(void);

/**
 * @brief Overwrites a guest function entry point with an unconditional trampoline hook.
 * @param[in] name Target guest symbol name.
 * @param[in] dst Destination hook function pointer.
 */
void macho_hook(const char *name, void *dst);

/**
 * @brief Hooks an ARM-mode guest function and returns a trampoline that calls the original (NULL if the function's
 *        first two instructions are PC-relative or it is Thumb). Call the trampoline with call_guest().
 */
void *macho_hook_orig(const char *name, void *dst);

/** @brief Copies Thumb code into the executable thunk arena; returns its address | 1. */
void *macho_alloc_thumb(const uint16_t *code, int halfwords);

/** @brief Rewrites the Thumb BL at unslid guest address `at` to call `target` (+-16 MB). Returns 1 on success. */
int macho_patch_thumb_bl(uint32_t at, uintptr_t target);

/**
 * @brief Invokes a guest function preserving r9 register.
 */
uint32_t call_guest(void *fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);

/**
 * @brief Invokes a 6-argument guest function preserving r9 register.
 */
uint32_t call_guest6(void *fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5);
