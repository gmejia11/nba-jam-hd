/**
 * @file cgraphics.h
 * @brief Software CoreGraphics: bitmap contexts, paths, images, gradients, CGFont text, UIGraphics, UIImage.
 */
#pragma once
#include <stdint.h>

typedef struct cg_ctx cg_ctx;

/** Current UIKit drawing context (UIGraphicsPushContext / UIGraphicsBeginImageContext), or NULL. */
cg_ctx *cg_current(void);

/** Blends coverage v (0-255) of the fill color at user-space point (x, y) of the context. */
void cg_plot_user(cg_ctx *c, float x, float y, uint8_t v);

/** Combined horizontal scale of the CTM (used to pick glyph pixel sizes). */
float cg_ctm_scale(cg_ctx *c);

/** Serializes FreeType / glyph cache use across threads (recursive). */
void cg_text_lock(void);
void cg_text_unlock(void);
