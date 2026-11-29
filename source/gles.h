/**
 * @file gles.h
 * @brief OpenGL ES 1.1 pipeline over vitaGL (game side is softfp, see gles.c).
 */
#pragma once
#include <stdint.h>

/** Initializes vitaGL and the texture that stands in for the CAEAGLLayer drawable. */
void gles_init(void);

/** Marks the currently bound renderbuffer as the CAEAGLLayer drawable (renderbufferStorage:fromDrawable:). */
void gles_drawable_storage(void);

/** presentRenderbuffer: draws the drawable texture rotated to the 960x544 screen and swaps. */
void gles_present(void);

// GL token (gles.c): a thread about to block gives it up and takes it back after.
int gles_yield_begin(void);
void gles_yield_end(int depth);
void gles_context_current(int has_ctx);
void gles_thread_exit(void);
