/**
 * @file vfp_vector.h
 * @brief VFP short-vector blocks rewritten as scalar code (see tools/vfp_vector_patch.py).
 * @details iPhone math libraries set FPSCR.LEN = 4 and run VFP instructions on register vectors. The Vita's
 *          Cortex-A9 has no short-vector mode (UNDEFINED instruction on the console; Vita3K silently computes
 *          only the first element). The tool unrolls every block of the executable into a table; vfp_vector_apply
 *          copies each block to the thunk arena (with a jump back) and makes the original jump to it.
 */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t start, end; // unslid: the vmsr that sets LEN=4, the address after the vmsr that clears it
    uint16_t n;          // halfwords of scalar code
    const uint16_t *code;
} vfp_vec_block;

/** @brief Installs the rewritten blocks (call from patch_init, before the game runs). Returns how many. */
int vfp_vector_apply(const vfp_vec_block *blocks, int count);
