/**
 * @file text.c
 * @brief UIKit string drawing (NSString UIStringDrawing) via FreeType, into the current CG context (cgraphics.c).
 * @details The game renders text into 8-bit gray CGBitmapContexts (UIGraphicsPushContext + drawInRect:withFont:)
 *          and uploads them as textures. Fonts: DATA_PATH "font.ttf" if present, else Vita system fonts.
 */
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "log.h"
#include "objc_rt.h"
#include "cgraphics.h"

// ---------------------------------------------------------------- FreeType glyph cache

typedef struct {
    uint32_t key; // size << 24 | codepoint
    int16_t left, top, adv;
    uint16_t w, h;
    uint8_t *bmp;
} glyph;

#define GLYPH_CACHE 4096
static glyph cache[GLYPH_CACHE];
static FT_Library ft;
static FT_Face faces[4];
static int nfaces = -1;

static void fonts_init(void) {
    static const char *paths[] = {DATA_PATH "font.ttf", "sa0:data/font/pvf/ltn0.pvf", "sa0:data/font/pvf/jpn0.pvf",
                                  "sa0:data/font/pvf/kr0.pvf"};
    nfaces = 0;
    if (FT_Init_FreeType(&ft)) {
        l_error("FreeType init failed: text disabled");
        return;
    }
    for (int i = 0; i < 4; i++)
        if (!FT_New_Face(ft, paths[i], 0, &faces[nfaces])) {
            l_info("font loaded: %s", paths[i]);
            nfaces++;
        }
    if (!nfaces)
        l_error("no fonts loaded: text disabled");
}

static uint32_t utf8_next(const unsigned char **p) {
    const unsigned char *s = *p;
    uint32_t c = *s++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    c &= extra ? 0x3F >> extra : 0xFF;
    while (extra-- && (*s & 0xC0) == 0x80)
        c = (c << 6) | (*s++ & 0x3F);
    *p = s;
    return c;
}

static const glyph *get_glyph(int size, uint32_t cp) {
    static glyph tmp;
    uint32_t key = (uint32_t)size << 24 | (cp & 0xFFFFFF);
    uint32_t h = (key * 2654435761u) % GLYPH_CACHE;
    glyph *g = NULL;
    for (int i = 0; i < 16; i++) {
        glyph *c = &cache[(h + i) % GLYPH_CACHE];
        if (c->key == key)
            return c;
        if (!c->key) {
            g = c;
            break;
        }
    }
    if (!g) {
        free(tmp.bmp);
        g = &tmp;
    }
    memset(g, 0, sizeof(*g));
    g->key = key;
    if (nfaces < 0)
        fonts_init();
    FT_Face f = NULL;
    for (int i = 0; i < nfaces && !f; i++)
        if (FT_Get_Char_Index(faces[i], cp))
            f = faces[i];
    if (!f) {
        g->adv = cp == ' ' ? size / 3 : size / 2;
        return g;
    }
    FT_Set_Pixel_Sizes(f, 0, size);
    if (FT_Load_Char(f, cp, FT_LOAD_RENDER))
        return g;
    FT_GlyphSlot s = f->glyph;
    g->left = s->bitmap_left;
    g->top = s->bitmap_top;
    g->adv = s->advance.x >> 6;
    g->w = s->bitmap.width;
    g->h = s->bitmap.rows;
    g->bmp = malloc(g->w * g->h + 1);
    for (int y = 0; y < g->h; y++)
        memcpy(g->bmp + y * g->w, s->bitmap.buffer + y * s->bitmap.pitch, g->w);
    return g;
}

static int line_height(int size) { return (size * 5 + 2) / 4; }
static int baseline(int size) { return (line_height(size) - size) / 2 + (size * 4 + 2) / 5; }

static int text_width(int size, const char *s, const char *end) {
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && (!end || (const char *)p < end);)
        w += get_glyph(size, utf8_next(&p))->adv;
    return w;
}

// ---------------------------------------------------------------- drawing into the current CG context

// Draws one line at UIKit point (x, y) (top-left of the line box) through the context's CTM, so it works in
// flipped (UIKit) and unflipped contexts alike. Glyphs are rasterized at the context's pixel scale.
static void draw_line(cg_ctx *c, const char *s, const char *end, int x, int y, int size) {
    float scale = cg_ctm_scale(c);
    int px = (int)(size * scale + 0.5f);
    if (px < 1)
        px = 1;
    float k = (float)size / px;
    float pen = x, base = baseline(px) * k;
    for (const unsigned char *p = (const unsigned char *)s; *p && (!end || (const char *)p < end);) {
        const glyph *g = get_glyph(px, utf8_next(&p));
        for (int gy = 0; gy < g->h; gy++)
            for (int gx = 0; gx < g->w; gx++) {
                uint8_t v = g->bmp[gy * g->w + gx];
                if (v)
                    cg_plot_user(c, pen + (g->left + gx + 0.5f) * k, y + base + (gy - g->top + 0.5f) * k, v);
            }
        pen += g->adv * k;
    }
}

static int font_px(id font) {
    if (!font)
        return 14;
    union { uint32_t u; float f; } v = {msg(font, "pointSize")};
    int s = (int)(v.f + 0.5f);
    return s > 0 ? s : 14;
}

// ---------------------------------------------------------------- NSString (UIStringDrawing)

// - (CGSize)sizeWithFont:(UIFont *)font
static void st_sizeWithFont(CGSize *ret, id self, SEL s, id font) {
    cg_text_lock();
    int size = font_px(font);
    ret->w = text_width(size, ns_cstr(self), NULL);
    ret->h = line_height(size);
    cg_text_unlock();
}
// - (CGSize)drawAtPoint:(CGPoint)p withFont:(UIFont *)font  -> ret, self, _cmd, x, y(stack), font(stack)
static void st_drawAtPoint(CGSize *ret, id self, SEL s, uint32_t x, uint32_t y, id font) {
    cg_text_lock();
    union { uint32_t u; float f; } fx = {x}, fy = {y};
    int size = font_px(font);
    if (cg_current())
        draw_line(cg_current(), ns_cstr(self), NULL, (int)fx.f, (int)fy.f, size);
    ret->w = text_width(size, ns_cstr(self), NULL);
    ret->h = line_height(size);
    cg_text_unlock();
}
// - (CGSize)drawInRect:(CGRect)r withFont:(UIFont *)font  (word-wrapped, left aligned)
static void st_drawInRect(CGSize *ret, id self, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, id font) {
    cg_text_lock();
    union { uint32_t u; float f; } fx = {x}, fy = {y}, fw = {w}, fh = {h};
    int size = font_px(font), lh = line_height(size), maxw = (int)fw.f, maxw_used = 0;
    const char *t = ns_cstr(self);
    int line_y = (int)fy.f;
    while (*t && line_y + lh <= (int)(fy.f + fh.f) + lh / 2) {
        // take words while they fit
        const char *line_end = t, *p = t;
        while (*p && *p != '\n') {
            const char *word_end = p;
            while (*word_end && *word_end != ' ' && *word_end != '\n')
                word_end++;
            if (text_width(size, t, word_end) > maxw && line_end != t)
                break;
            line_end = word_end;
            p = *word_end == ' ' ? word_end + 1 : word_end;
        }
        if (line_end == t) // single word longer than the line
            line_end = p;
        int lw = text_width(size, t, line_end);
        if (lw > maxw_used)
            maxw_used = lw;
        if (cg_current())
            draw_line(cg_current(), t, line_end, (int)fx.f, line_y, size);
        line_y += lh;
        t = line_end;
        while (*t == ' ' || *t == '\n')
            t++;
    }
    ret->w = maxw_used;
    ret->h = line_y - (int)fy.f;
    cg_text_unlock();
}

static const host_method nsstring_drawing[] = {
    {"sizeWithFont:", st_sizeWithFont}, {"drawAtPoint:withFont:", st_drawAtPoint},
    {"drawInRect:withFont:", st_drawInRect}, {NULL, NULL}};

const host_class_def text_classes[] = {
    {"NSString", NULL, HOST_CATEGORY, nsstring_drawing, NULL},
    {NULL}};

// CoreGraphics contexts moved to cgraphics.c; kept so the import router table stays the same.
const import_entry text_imports[] = {
    {"_text_placeholder_", 0, 0},
};
const int text_imports_count = sizeof(text_imports) / sizeof(text_imports[0]);

// ---------------------------------------------------------------- loader UI text

// Renders one line of white text (alpha = coverage) into a new RGBA8 buffer, top row first.
// Used by the loader's own menus (uikit.c). The caller frees *out.
static int render_rgba(const char *s, int size, uint8_t **out, int *w, int *h);
int text_render_rgba(const char *s, int size, uint8_t **out, int *w, int *h) {
    cg_text_lock();
    int r = render_rgba(s, size, out, w, h);
    cg_text_unlock();
    return r;
}
static int render_rgba(const char *s, int size, uint8_t **out, int *w, int *h) {
    if (nfaces < 0)
        fonts_init();
    *w = text_width(size, s, NULL) + 2, *h = line_height(size);
    if (*w <= 2 || nfaces <= 0)
        return 0;
    uint8_t *px = calloc((size_t)*w * *h, 4);
    if (!px)
        return 0;
    int pen = 1, base = baseline(size);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        const glyph *g = get_glyph(size, utf8_next(&p));
        for (int gy = 0; gy < g->h; gy++) {
            int row = base - g->top + gy;
            if (row < 0 || row >= *h)
                continue;
            for (int gx = 0; gx < g->w; gx++) {
                int col = pen + g->left + gx;
                if (col < 0 || col >= *w)
                    continue;
                uint8_t *d = px + ((size_t)row * *w + col) * 4;
                uint8_t v = g->bmp[gy * g->w + gx];
                if (v > d[3])
                    d[0] = d[1] = d[2] = 255, d[3] = v;
            }
        }
        pen += g->adv;
    }
    *out = px;
    return 1;
}
