/**
 * @file cgraphics.c
 * @brief Software CoreGraphics for iOS games: CGBitmapContext (RGBA / gray / alpha-only), CTM and graphics state
 *        stack, rectangular clipping, paths (lines, curves, arcs, ellipses) filled and stroked with antialiasing,
 *        CGImage (PNG / CgBI decode, sub-images, drawing), linear gradients, CGFont text (FreeType from the game's
 *        own TTF), UIGraphics image contexts and a UIImage host class.
 * @details Conventions: user space is transformed by the CTM to CG device space (origin bottom-left, y up). The
 *          rasterizer works in pixel space (x right, y down from the top row of the bitmap): Y = height - dy.
 *          Colors are premultiplied RGBA floats. All functions with CGFloat arguments are SOFTFP (iOS ABI).
 */
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_ADVANCES_H
#include <math.h>
#include <png.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cgbi.h"
#include "cgraphics.h"
#include "hle.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"

#define CLS(name) objc_getClass(name)

typedef struct {
    float a, b, c, d, tx, ty;
} affine;
static const affine IDENTITY = {1, 0, 0, 1, 0, 0};

static affine aff_mul(affine t, affine m) { // t applied first, then m
    return (affine){t.a * m.a + t.b * m.c, t.a * m.b + t.b * m.d, t.c * m.a + t.d * m.c, t.c * m.b + t.d * m.d,
                    t.tx * m.a + t.ty * m.c + m.tx, t.tx * m.b + t.ty * m.d + m.ty};
}
static affine aff_invert(affine m) {
    float det = m.a * m.d - m.b * m.c;
    if (det == 0)
        return IDENTITY;
    float id = 1.0f / det;
    return (affine){m.d * id, -m.b * id, -m.c * id, m.a * id, (m.c * m.ty - m.d * m.tx) * id,
                    (m.b * m.tx - m.a * m.ty) * id};
}
static void aff_apply(affine m, float x, float y, float *ox, float *oy) {
    *ox = m.a * x + m.c * y + m.tx;
    *oy = m.b * x + m.d * y + m.ty;
}

// ---------------------------------------------------------------- objects

typedef struct cg_font cg_font;

typedef struct {
    affine ctm;
    float fill[4], stroke[4]; // straight RGBA
    float line_width, alpha;
    int cx0, cy0, cx1, cy1; // clip, pixel space [x0, x1) x [y0, y1)
    cg_font *font;
    float font_size;
    affine text_matrix;
    int text_mode, blend;
} gstate;

struct cg_ctx {
    uint8_t *data;
    int w, h, bpr, bpp; // bytes per pixel: 1 (gray or alpha-only) or 4
    int ri, gi, bi, ai; // channel byte offsets (-1: absent)
    int alpha_only, owns;
    gstate gs, stack[16];
    int nstack;
    // current path, pixel space
    float *pts;
    int npts, cap;
    int *subs; // start index of each subpath; sign bit set = closed
    int nsubs, subcap;
    float cur_x, cur_y, start_x, start_y; // user space
    int has_cur;
};

typedef struct {
    uint32_t magic; // 'CGIm'
    int w, h;
    uint8_t *px; // premultiplied RGBA, top row first
} cg_image;
#define IMAGE_MAGIC 0x6D494743u

typedef struct {
    uint8_t *data;
    uint32_t len;
} cg_provider;

struct cg_font {
    FT_Face face;
    uint8_t *data;
};

typedef struct {
    int n;
    float *rgba, *loc;
} cg_gradient;

// CGColor shares UIColor's layout so that -[UIColor CGColor] (returning self) works with these functions.
typedef struct {
    objc_class *isa;
    float r, g, b, a;
} cg_color;

static FT_Library ftlib;
static int ft_ready;

// FreeType and the glyph caches are not thread-safe, and games draw text from several threads: one recursive
// lock serializes all text work (also used by text.c).
static pthread_mutex_t text_lock;
static pthread_once_t text_lock_once = PTHREAD_ONCE_INIT;
static void text_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&text_lock, &a);
}
void cg_text_lock(void) {
    pthread_once(&text_lock_once, text_lock_init);
    pthread_mutex_lock(&text_lock);
}
void cg_text_unlock(void) { pthread_mutex_unlock(&text_lock); }

// ---------------------------------------------------------------- pixel blending

enum { BLEND_NORMAL = 0, BLEND_CLEAR = 16, BLEND_COPY = 17 };

// src: premultiplied RGBA (0..1), already scaled by coverage and global alpha.
static void blend_px(cg_ctx *c, int x, int y, const float *s, int mode) {
    uint8_t *p = c->data + (size_t)y * c->bpr + (size_t)x * c->bpp;
    float k = mode == BLEND_NORMAL ? 1.0f - s[3] : 0.0f;
    if (c->bpp == 1) {
        float v = c->alpha_only ? s[3] : 0.299f * s[0] + 0.587f * s[1] + 0.114f * s[2];
        float d = p[0] / 255.0f;
        float o = mode == BLEND_CLEAR ? d * (1.0f - s[3]) : v + d * k;
        p[0] = (uint8_t)(fminf(fmaxf(o, 0), 1) * 255.0f + 0.5f);
        return;
    }
    const int idx[4] = {c->ri, c->gi, c->bi, c->ai};
    for (int i = 0; i < 4; i++) {
        if (idx[i] < 0)
            continue;
        float d = p[idx[i]] / 255.0f;
        float o = mode == BLEND_CLEAR ? d * (1.0f - s[3]) : s[i] + d * k;
        p[idx[i]] = (uint8_t)(fminf(fmaxf(o, 0), 1) * 255.0f + 0.5f);
    }
}
static void blend_color_cov(cg_ctx *c, int x, int y, const float *rgba, float cov) {
    float a = rgba[3] * c->gs.alpha * cov;
    float s[4] = {rgba[0] * a, rgba[1] * a, rgba[2] * a, a};
    int mode = c->gs.blend;
    if (mode == BLEND_COPY) { // replace by coverage
        uint8_t *p = c->data + (size_t)y * c->bpr + (size_t)x * c->bpp;
        float t[4] = {s[0], s[1], s[2], s[3]};
        if (cov < 1.0f && cov > 0) { // keep the uncovered part of the destination
            float keep = 1.0f - cov;
            if (c->bpp == 4) {
                const int idx[4] = {c->ri, c->gi, c->bi, c->ai};
                for (int i = 0; i < 4; i++)
                    if (idx[i] >= 0)
                        t[i] += p[idx[i]] / 255.0f * keep;
            }
        }
        blend_px(c, x, y, t, BLEND_COPY);
        return;
    }
    blend_px(c, x, y, s, mode == BLEND_CLEAR ? BLEND_CLEAR : BLEND_NORMAL);
}
static int in_clip(cg_ctx *c, int x, int y) {
    return x >= c->gs.cx0 && x < c->gs.cx1 && y >= c->gs.cy0 && y < c->gs.cy1;
}

// user -> pixel space
static void to_px(cg_ctx *c, float x, float y, float *X, float *Y) {
    float dx, dy;
    aff_apply(c->gs.ctm, x, y, &dx, &dy);
    *X = dx;
    *Y = c->h - dy;
}
static affine px_to_user(cg_ctx *c) {
    // pixel (X, Y) -> device (X, h - Y) -> user (inverse CTM)
    affine flip = {1, 0, 0, -1, 0, (float)c->h};
    return aff_mul(flip, aff_invert(c->gs.ctm));
}

void cg_plot_user(cg_ctx *c, float x, float y, uint8_t v) {
    if (!c || !v)
        return;
    float X, Y;
    to_px(c, x, y, &X, &Y);
    int ix = (int)floorf(X), iy = (int)floorf(Y);
    if (in_clip(c, ix, iy))
        blend_color_cov(c, ix, iy, c->gs.fill, v / 255.0f);
}
float cg_ctm_scale(cg_ctx *c) { return c ? sqrtf(fabsf(c->gs.ctm.a * c->gs.ctm.d - c->gs.ctm.b * c->gs.ctm.c)) : 1.0f; }

// ---------------------------------------------------------------- rasterizer (nonzero winding, 4 sub-scanlines)

static void raster_fill(cg_ctx *c, const float *pts, const int *subs, int nsubs, int npts, const float *rgba) {
    if (npts < 3)
        return;
    float ymin = 1e9f, ymax = -1e9f, xmin = 1e9f, xmax = -1e9f;
    for (int i = 0; i < npts; i++) {
        ymin = fminf(ymin, pts[2 * i + 1]), ymax = fmaxf(ymax, pts[2 * i + 1]);
        xmin = fminf(xmin, pts[2 * i]), xmax = fmaxf(xmax, pts[2 * i]);
    }
    int y0 = (int)floorf(ymin), y1 = (int)ceilf(ymax), x0 = (int)floorf(xmin), x1 = (int)ceilf(xmax) + 1;
    if (y0 < c->gs.cy0)
        y0 = c->gs.cy0;
    if (y1 > c->gs.cy1)
        y1 = c->gs.cy1;
    if (x0 < c->gs.cx0)
        x0 = c->gs.cx0;
    if (x1 > c->gs.cx1)
        x1 = c->gs.cx1;
    if (y0 >= y1 || x0 >= x1)
        return;
    int span = x1 - x0;
    float *acc = malloc(span * sizeof(float));
    struct {
        float x;
        int dir;
    } *xs = malloc(npts * sizeof(*xs));
    for (int y = y0; y < y1; y++) {
        memset(acc, 0, span * sizeof(float));
        int any = 0;
        for (int s = 0; s < 4; s++) {
            float sy = y + (s + 0.5f) / 4.0f;
            int n = 0;
            for (int k = 0; k < nsubs; k++) {
                int a = subs[k] & 0x7FFFFFFF, b = k + 1 < nsubs ? subs[k + 1] & 0x7FFFFFFF : npts;
                for (int i = a; i < b; i++) {
                    int j = i + 1 < b ? i + 1 : a; // polygons are always closed for filling
                    float ax = pts[2 * i], ay = pts[2 * i + 1], bx = pts[2 * j], by = pts[2 * j + 1];
                    if ((ay <= sy && by > sy) || (by <= sy && ay > sy)) {
                        float t = (sy - ay) / (by - ay);
                        xs[n].x = ax + t * (bx - ax);
                        xs[n].dir = by > ay ? 1 : -1;
                        n++;
                    }
                }
            }
            for (int i = 1; i < n; i++) // insertion sort (few crossings per line)
                for (int j = i; j > 0 && xs[j - 1].x > xs[j].x; j--) {
                    float tx = xs[j].x;
                    int td = xs[j].dir;
                    xs[j] = xs[j - 1];
                    xs[j - 1].x = tx, xs[j - 1].dir = td;
                }
            int wind = 0;
            for (int i = 0; i + 1 < n; i++) {
                wind += xs[i].dir;
                if (!wind)
                    continue;
                float xa = fmaxf(xs[i].x, (float)x0), xb = fminf(xs[i + 1].x, (float)x1);
                if (xb <= xa)
                    continue;
                any = 1;
                for (int px = (int)floorf(xa); px < (int)ceilf(xb); px++) {
                    float ov = fminf(xb, px + 1.0f) - fmaxf(xa, (float)px);
                    if (ov > 0 && px >= x0 && px < x1)
                        acc[px - x0] += ov * 0.25f;
                }
            }
        }
        if (!any)
            continue;
        for (int x = x0; x < x1; x++) {
            float cov = acc[x - x0];
            if (cov > 0.002f)
                blend_color_cov(c, x, y, rgba, cov > 1 ? 1 : cov);
        }
    }
    free(acc);
    free(xs);
}

// ---------------------------------------------------------------- path building

static void path_reset(cg_ctx *c) {
    c->npts = c->nsubs = 0;
    c->has_cur = 0;
}
static void path_push_px(cg_ctx *c, float X, float Y) {
    if (c->npts == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        c->pts = realloc(c->pts, c->cap * 2 * sizeof(float));
    }
    c->pts[2 * c->npts] = X;
    c->pts[2 * c->npts + 1] = Y;
    c->npts++;
}
static void path_move(cg_ctx *c, float x, float y) {
    if (c->nsubs == c->subcap) {
        c->subcap = c->subcap ? c->subcap * 2 : 16;
        c->subs = realloc(c->subs, c->subcap * sizeof(int));
    }
    c->subs[c->nsubs++] = c->npts;
    float X, Y;
    to_px(c, x, y, &X, &Y);
    path_push_px(c, X, Y);
    c->cur_x = c->start_x = x, c->cur_y = c->start_y = y;
    c->has_cur = 1;
}
static void path_line(cg_ctx *c, float x, float y) {
    if (!c->has_cur) {
        path_move(c, x, y);
        return;
    }
    float X, Y;
    to_px(c, x, y, &X, &Y);
    path_push_px(c, X, Y);
    c->cur_x = x, c->cur_y = y;
}
static void path_close(cg_ctx *c) {
    if (!c->nsubs)
        return;
    c->subs[c->nsubs - 1] |= 0x80000000;
    c->cur_x = c->start_x, c->cur_y = c->start_y;
}
static void path_cubic(cg_ctx *c, float x1, float y1, float x2, float y2, float x, float y) {
    float x0 = c->cur_x, y0 = c->cur_y;
    for (int i = 1; i <= 16; i++) {
        float t = i / 16.0f, u = 1 - t;
        float px = u * u * u * x0 + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x;
        float py = u * u * u * y0 + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y;
        path_line(c, px, py);
    }
}
static void path_ellipse(cg_ctx *c, float x, float y, float w, float h) {
    float cx = x + w / 2, cy = y + h / 2, rx = w / 2, ry = h / 2;
    path_move(c, cx + rx, cy);
    for (int i = 1; i < 48; i++) {
        float t = i * 2 * (float)M_PI / 48;
        path_line(c, cx + rx * cosf(t), cy + ry * sinf(t));
    }
    path_close(c);
}
static void path_rect(cg_ctx *c, float x, float y, float w, float h) {
    path_move(c, x, y);
    path_line(c, x + w, y);
    path_line(c, x + w, y + h);
    path_line(c, x, y + h);
    path_close(c);
}
// CGContextAddArcToPoint: line to the tangent point on (cur->p1), arc of radius r tangent to (p1->p2)
static void path_arc_to(cg_ctx *c, float x1, float y1, float x2, float y2, float r) {
    float x0 = c->cur_x, y0 = c->cur_y;
    float v1x = x0 - x1, v1y = y0 - y1, v2x = x2 - x1, v2y = y2 - y1;
    float l1 = sqrtf(v1x * v1x + v1y * v1y), l2 = sqrtf(v2x * v2x + v2y * v2y);
    if (l1 < 1e-6f || l2 < 1e-6f || r <= 0) {
        path_line(c, x1, y1);
        return;
    }
    v1x /= l1, v1y /= l1, v2x /= l2, v2y /= l2;
    float cosang = v1x * v2x + v1y * v2y;
    float ang = acosf(fmaxf(-1, fminf(1, cosang)));
    if (ang < 1e-4f || fabsf(ang - (float)M_PI) < 1e-4f) {
        path_line(c, x1, y1);
        return;
    }
    float dist = r / tanf(ang / 2);
    float t1x = x1 + v1x * dist, t1y = y1 + v1y * dist, t2x = x1 + v2x * dist, t2y = y1 + v2y * dist;
    float bx = v1x + v2x, by = v1y + v2y, bl = sqrtf(bx * bx + by * by);
    float cd = r / sinf(ang / 2);
    float ccx = x1 + bx / bl * cd, ccy = y1 + by / bl * cd;
    float a0 = atan2f(t1y - ccy, t1x - ccx), a1 = atan2f(t2y - ccy, t2x - ccx);
    float da = a1 - a0;
    while (da > (float)M_PI)
        da -= 2 * (float)M_PI;
    while (da < -(float)M_PI)
        da += 2 * (float)M_PI;
    path_line(c, t1x, t1y);
    int steps = 8;
    for (int i = 1; i <= steps; i++) {
        float a = a0 + da * i / steps;
        path_line(c, ccx + r * cosf(a), ccy + r * sinf(a));
    }
}

static void fill_current_path(cg_ctx *c) {
    raster_fill(c, c->pts, c->subs, c->nsubs, c->npts, c->gs.fill);
    path_reset(c);
}

// Stroke: one quad per segment plus a square at each joint, all oriented the same way (nonzero union).
static void add_quad(float **q, int *nq, int *cap, int **subs, int *ns, int *scap, const float *v) {
    if (*nq + 4 > *cap) {
        *cap = (*nq + 4) * 2;
        *q = realloc(*q, *cap * 2 * sizeof(float));
    }
    if (*ns == *scap) {
        *scap = *scap ? *scap * 2 : 32;
        *subs = realloc(*subs, *scap * sizeof(int));
    }
    float area = 0;
    for (int i = 0; i < 4; i++) {
        int j = (i + 1) & 3;
        area += v[2 * i] * v[2 * j + 1] - v[2 * j] * v[2 * i + 1];
    }
    (*subs)[(*ns)++] = *nq;
    for (int i = 0; i < 4; i++) {
        int k = area >= 0 ? i : 3 - i;
        (*q)[2 * (*nq)] = v[2 * k];
        (*q)[2 * (*nq) + 1] = v[2 * k + 1];
        (*nq)++;
    }
}
static void stroke_polyline(cg_ctx *c, const float *pts, const int *subs, int nsubs, int npts) {
    float hw = c->gs.line_width * cg_ctm_scale(c) / 2;
    if (hw < 0.5f)
        hw = 0.5f;
    float *q = NULL;
    int nq = 0, cap = 0, *qs = NULL, ns = 0, scap = 0;
    for (int k = 0; k < nsubs; k++) {
        int closed = subs[k] < 0 || (subs[k] & 0x80000000);
        int a = subs[k] & 0x7FFFFFFF, b = k + 1 < nsubs ? subs[k + 1] & 0x7FFFFFFF : npts;
        int nseg = closed ? b - a : b - a - 1;
        for (int i = 0; i < nseg; i++) {
            int i0 = a + i, i1 = a + (i + 1) % (b - a);
            float ax = pts[2 * i0], ay = pts[2 * i0 + 1], bx = pts[2 * i1], by = pts[2 * i1 + 1];
            float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
            if (l < 1e-6f)
                continue;
            float nx = -dy / l * hw, ny = dx / l * hw;
            float v[8] = {ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny};
            add_quad(&q, &nq, &cap, &qs, &ns, &scap, v);
            float j[8] = {bx - hw, by - hw, bx + hw, by - hw, bx + hw, by + hw, bx - hw, by + hw};
            if (hw > 1.0f)
                add_quad(&q, &nq, &cap, &qs, &ns, &scap, j);
        }
    }
    if (nq)
        raster_fill(c, q, qs, ns, nq, c->gs.stroke);
    free(q);
    free(qs);
}

// ---------------------------------------------------------------- CGBitmapContext

static void reset_state(cg_ctx *c) {
    gstate *g = &c->gs;
    memset(g, 0, sizeof(*g));
    g->ctm = IDENTITY;
    g->fill[3] = g->stroke[3] = 1; // black
    g->line_width = 1;
    g->alpha = 1;
    g->cx1 = c->w, g->cy1 = c->h;
    g->font_size = 12;
    g->text_matrix = IDENTITY;
}

#define CS_GRAY ((void *)1)
#define CS_RGB ((void *)3)

// kCGImageAlpha: 0 None, 1 PremultipliedLast, 2 PremultipliedFirst, 3 Last, 4 First, 5 NoneSkipLast,
// 6 NoneSkipFirst, 7 Only; byte order: 0x2000 = 32-bit little endian (BGRA / ABGR in memory)
static cg_ctx *ctx_new(void *data, int w, int h, int bpr, void *cs, uint32_t info) {
    cg_ctx *c = calloc(1, sizeof(*c));
    int alpha = info & 0x1F, little = (info & 0x7000) == 0x2000;
    c->w = w, c->h = h;
    c->ri = c->gi = c->bi = c->ai = -1;
    if (cs == CS_GRAY || alpha == 7 || (bpr && w && bpr / w == 1)) {
        c->bpp = 1;
        c->alpha_only = alpha == 7;
    } else {
        c->bpp = 4;
        int first = alpha == 2 || alpha == 4 || alpha == 6, has_a = alpha >= 1 && alpha <= 4;
        // logical order (big endian): A,R,G,B when "first", else R,G,B,A
        int lr = first ? 1 : 0, lg = first ? 2 : 1, lb = first ? 3 : 2, la = first ? 0 : 3;
        if (little)
            lr = 3 - lr, lg = 3 - lg, lb = 3 - lb, la = 3 - la;
        c->ri = lr, c->gi = lg, c->bi = lb, c->ai = has_a ? la : -1;
    }
    c->bpr = bpr ? bpr : w * c->bpp;
    c->data = data;
    if (!data) {
        c->data = calloc(1, (size_t)c->bpr * h + 16);
        c->owns = 1;
    }
    reset_state(c);
    return c;
}
static cg_ctx *cg_BitmapContextCreate(void *data, int w, int h, int bpc, int bpr, void *cs, uint32_t info) {
    if (w <= 0 || h <= 0)
        return NULL;
    cg_ctx *c = ctx_new(data, w, h, bpr, cs, info);
    l_debug("CG: BitmapContextCreate(%p, %dx%d, bpc %d, bpr %d, cs %p, info 0x%X) -> %p bpp %d", data, w, h, bpc, bpr,
            cs, (unsigned)info, c, c->bpp);
    return c;
}
// UIGraphics context stack, per thread as on iOS.
#define CTX_THREADS 32
static struct {
    SceUID tid;
    cg_ctx *stack[16];
    int n;
} ctx_threads[CTX_THREADS];
static struct { SceUID tid; cg_ctx *stack[16]; int n; } *ctx_slot(void) {
    SceUID tid = sceKernelGetThreadId();
    for (int i = 0; i < CTX_THREADS; i++)
        if (ctx_threads[i].tid == tid)
            return (void *)&ctx_threads[i];
    for (int i = 0; i < CTX_THREADS; i++)
        if (__sync_bool_compare_and_swap(&ctx_threads[i].tid, 0, tid)) {
            ctx_threads[i].n = 0;
            return (void *)&ctx_threads[i];
        }
    return (void *)&ctx_threads[0];
}
#define ctx_stack (ctx_slot()->stack)
#define nctx (ctx_slot()->n)
cg_ctx *cg_current(void) {
    int n = nctx;
    return n ? ctx_stack[n - 1] : NULL;
}

static void ctx_free(cg_ctx *c) {
    if (!c)
        return;
    for (int t = 0; t < CTX_THREADS; t++)
        for (int i = 0; i < ctx_threads[t].n; i++)
            if (ctx_threads[t].stack[i] == c)
                ctx_threads[t].stack[i] = NULL;
    if (c->owns)
        free(c->data);
    free(c->pts);
    free(c->subs);
    free(c);
}
static void cg_ContextRelease(cg_ctx *c) { ctx_free(c); }
static cg_ctx *cg_ContextRetain(cg_ctx *c) { return c; }
static void *cg_ColorSpaceGray(void) { return CS_GRAY; }
static void *cg_ColorSpaceRGB(void) { return CS_RGB; }
static void cg_noop(void) {}

static void cg_SaveGState(cg_ctx *c) {
    if (c && c->nstack < 16)
        c->stack[c->nstack++] = c->gs;
}
static void cg_RestoreGState(cg_ctx *c) {
    if (c && c->nstack)
        c->gs = c->stack[--c->nstack];
}
SOFTFP static void cg_TranslateCTM(cg_ctx *c, float tx, float ty) {
    if (c)
        c->gs.ctm = aff_mul((affine){1, 0, 0, 1, tx, ty}, c->gs.ctm);
}
SOFTFP static void cg_ScaleCTM(cg_ctx *c, float sx, float sy) {
    if (c)
        c->gs.ctm = aff_mul((affine){sx, 0, 0, sy, 0, 0}, c->gs.ctm);
}
SOFTFP static void cg_RotateCTM(cg_ctx *c, float a) {
    if (c)
        c->gs.ctm = aff_mul((affine){cosf(a), sinf(a), -sinf(a), cosf(a), 0, 0}, c->gs.ctm);
}
SOFTFP static void cg_ConcatCTM(cg_ctx *c, float a, float b, float cc, float d, float tx, float ty) {
    if (c)
        c->gs.ctm = aff_mul((affine){a, b, cc, d, tx, ty}, c->gs.ctm);
}
SOFTFP static void cg_SetRGBFillColor(cg_ctx *c, float r, float g, float b, float a) {
    if (c)
        c->gs.fill[0] = r, c->gs.fill[1] = g, c->gs.fill[2] = b, c->gs.fill[3] = a;
}
SOFTFP static void cg_SetRGBStrokeColor(cg_ctx *c, float r, float g, float b, float a) {
    if (c)
        c->gs.stroke[0] = r, c->gs.stroke[1] = g, c->gs.stroke[2] = b, c->gs.stroke[3] = a;
}
SOFTFP static void cg_SetGrayFillColor(cg_ctx *c, float gray, float a) { cg_SetRGBFillColor(c, gray, gray, gray, a); }
SOFTFP static void cg_SetGrayStrokeColor(cg_ctx *c, float gray, float a) {
    cg_SetRGBStrokeColor(c, gray, gray, gray, a);
}
static void cg_SetFillColor(cg_ctx *c, const float *v) {
    if (c && v)
        memcpy(c->gs.fill, v, 16);
}
static void cg_SetStrokeColor(cg_ctx *c, const float *v) {
    if (c && v)
        memcpy(c->gs.stroke, v, 16);
}
static void cg_SetFillColorWithColor(cg_ctx *c, cg_color *col) {
    if (c && col)
        memcpy(c->gs.fill, &col->r, 16);
}
static void cg_SetStrokeColorWithColor(cg_ctx *c, cg_color *col) {
    if (c && col)
        memcpy(c->gs.stroke, &col->r, 16);
}
SOFTFP static void cg_SetLineWidth(cg_ctx *c, float w) {
    if (c)
        c->gs.line_width = w;
}
SOFTFP static void cg_SetAlpha(cg_ctx *c, float a) {
    if (c)
        c->gs.alpha = a;
}
static void cg_SetBlendMode(cg_ctx *c, int m) {
    if (c)
        c->gs.blend = m == BLEND_CLEAR || m == BLEND_COPY ? m : BLEND_NORMAL;
}
static void cg_SetTextDrawingMode(cg_ctx *c, int m) {
    if (c)
        c->gs.text_mode = m;
}
SOFTFP static void cg_SetTextMatrix(cg_ctx *c, float a, float b, float cc, float d, float tx, float ty) {
    if (c)
        c->gs.text_matrix = (affine){a, b, cc, d, tx, ty};
}
static void cg_SetFont(cg_ctx *c, cg_font *f) {
    if (c)
        c->gs.font = f;
}
SOFTFP static void cg_SetFontSize(cg_ctx *c, float s) {
    if (c)
        c->gs.font_size = s;
}
SOFTFP static void cg_ClipToRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    float xs[4], ys[4];
    to_px(c, x, y, &xs[0], &ys[0]);
    to_px(c, x + w, y, &xs[1], &ys[1]);
    to_px(c, x + w, y + h, &xs[2], &ys[2]);
    to_px(c, x, y + h, &xs[3], &ys[3]);
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int i = 0; i < 4; i++)
        x0 = fminf(x0, xs[i]), x1 = fmaxf(x1, xs[i]), y0 = fminf(y0, ys[i]), y1 = fmaxf(y1, ys[i]);
    int ix0 = (int)floorf(x0 + 0.5f), ix1 = (int)floorf(x1 + 0.5f), iy0 = (int)floorf(y0 + 0.5f),
        iy1 = (int)floorf(y1 + 0.5f);
    gstate *g = &c->gs;
    if (ix0 > g->cx0)
        g->cx0 = ix0;
    if (iy0 > g->cy0)
        g->cy0 = iy0;
    if (ix1 < g->cx1)
        g->cx1 = ix1;
    if (iy1 < g->cy1)
        g->cy1 = iy1;
}

// paths
static void cg_BeginPath(cg_ctx *c) {
    if (c)
        path_reset(c);
}
SOFTFP static void cg_MoveToPoint(cg_ctx *c, float x, float y) {
    if (c)
        path_move(c, x, y);
}
SOFTFP static void cg_AddLineToPoint(cg_ctx *c, float x, float y) {
    if (c)
        path_line(c, x, y);
}
SOFTFP static void cg_AddCurveToPoint(cg_ctx *c, float x1, float y1, float x2, float y2, float x, float y) {
    if (c)
        path_cubic(c, x1, y1, x2, y2, x, y);
}
SOFTFP static void cg_AddQuadCurveToPoint(cg_ctx *c, float cx, float cy, float x, float y) {
    if (c)
        path_cubic(c, c->cur_x + 2.0f / 3 * (cx - c->cur_x), c->cur_y + 2.0f / 3 * (cy - c->cur_y),
                   x + 2.0f / 3 * (cx - x), y + 2.0f / 3 * (cy - y), x, y);
}
SOFTFP static void cg_AddArcToPoint(cg_ctx *c, float x1, float y1, float x2, float y2, float r) {
    if (c)
        path_arc_to(c, x1, y1, x2, y2, r);
}
SOFTFP static void cg_AddArc(cg_ctx *c, float x, float y, float r, float a0, float a1, int clockwise) {
    if (!c)
        return;
    float da = a1 - a0;
    if (clockwise && da > 0)
        da -= 2 * (float)M_PI;
    if (!clockwise && da < 0)
        da += 2 * (float)M_PI;
    int steps = (int)(fabsf(da) / (2 * (float)M_PI) * 48) + 2;
    for (int i = 0; i <= steps; i++) {
        float a = a0 + da * i / steps;
        if (i == 0 && !c->has_cur)
            path_move(c, x + r * cosf(a), y + r * sinf(a));
        else
            path_line(c, x + r * cosf(a), y + r * sinf(a));
    }
}
SOFTFP static void cg_AddRect(cg_ctx *c, float x, float y, float w, float h) {
    if (c)
        path_rect(c, x, y, w, h);
}
SOFTFP static void cg_AddEllipseInRect(cg_ctx *c, float x, float y, float w, float h) {
    if (c)
        path_ellipse(c, x, y, w, h);
}
static void cg_ClosePath(cg_ctx *c) {
    if (c)
        path_close(c);
}
static void cg_FillPath(cg_ctx *c) {
    if (c)
        fill_current_path(c);
}
static void cg_StrokePath(cg_ctx *c) {
    if (!c)
        return;
    stroke_polyline(c, c->pts, c->subs, c->nsubs, c->npts);
    path_reset(c);
}
static void cg_DrawPath(cg_ctx *c, int mode) { // 0 fill, 1 eofill, 2 stroke, 3 fill+stroke, 4 eofill+stroke
    if (!c)
        return;
    if (mode != 2)
        raster_fill(c, c->pts, c->subs, c->nsubs, c->npts, c->gs.fill);
    if (mode >= 2)
        stroke_polyline(c, c->pts, c->subs, c->nsubs, c->npts);
    path_reset(c);
}
SOFTFP static void cg_FillRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    path_reset(c);
    path_rect(c, x, y, w, h);
    fill_current_path(c);
}
SOFTFP static void cg_ClearRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    int blend = c->gs.blend;
    c->gs.blend = BLEND_CLEAR;
    float save[4];
    memcpy(save, c->gs.fill, 16);
    c->gs.fill[3] = 1;
    cg_FillRect(c, x, y, w, h);
    memcpy(c->gs.fill, save, 16);
    c->gs.blend = blend;
}
SOFTFP static void cg_StrokeRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    path_reset(c);
    path_rect(c, x, y, w, h);
    cg_StrokePath(c);
}
SOFTFP static void cg_FillEllipseInRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    path_reset(c);
    path_ellipse(c, x, y, w, h);
    fill_current_path(c);
}
SOFTFP static void cg_StrokeEllipseInRect(cg_ctx *c, float x, float y, float w, float h) {
    if (!c)
        return;
    path_reset(c);
    path_ellipse(c, x, y, w, h);
    cg_StrokePath(c);
}
static void cg_StrokeLineSegments(cg_ctx *c, const float *p, uint32_t n) {
    if (!c || !p)
        return;
    path_reset(c);
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        path_move(c, p[2 * i], p[2 * i + 1]);
        path_line(c, p[2 * i + 2], p[2 * i + 3]);
    }
    cg_StrokePath(c);
}

// ---------------------------------------------------------------- CGImage

static cg_image *image_new(int w, int h) {
    cg_image *im = calloc(1, sizeof(*im));
    im->magic = IMAGE_MAGIC;
    im->w = w, im->h = h;
    im->px = calloc((size_t)w * h, 4);
    return im;
}
static void image_free(cg_image *im) {
    if (im && im->magic == IMAGE_MAGIC) {
        im->magic = 0;
        free(im->px);
        free(im);
    }
}
static int image_w(cg_image *im) { return im && im->magic == IMAGE_MAGIC ? im->w : 0; }
static int image_h(cg_image *im) { return im && im->magic == IMAGE_MAGIC ? im->h : 0; }
static cg_image *cg_ImageRetain(cg_image *im) { return im; }
static void cg_ImageRelease(cg_image *im) { (void)im; } // images are shared by UIImage objects: never freed

static cg_image *image_from_png(const uint8_t *data, uint32_t len) {
    if (!data || len < 8)
        return NULL;
    l_debug("CG: decode PNG %u bytes (%s)", (unsigned)len, cgbi_is(data, len) ? "CgBI" : "png");
    if (cgbi_is(data, len)) {
        int w, h, bpp;
        uint8_t *px = cgbi_decode(data, len, &w, &h, &bpp, malloc);
        if (!px)
            return NULL;
        cg_image *im = calloc(1, sizeof(*im));
        im->magic = IMAGE_MAGIC, im->w = w, im->h = h, im->px = px;
        return im;
    }
    png_image pi;
    memset(&pi, 0, sizeof(pi));
    pi.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&pi, data, len))
        return NULL;
    pi.format = PNG_FORMAT_RGBA;
    cg_image *im = image_new(pi.width, pi.height);
    if (!png_image_finish_read(&pi, NULL, im->px, 0, NULL)) {
        png_image_free(&pi);
        image_free(im);
        return NULL;
    }
    for (size_t i = 0; i < (size_t)im->w * im->h; i++) { // premultiply
        uint8_t *p = im->px + i * 4;
        p[0] = p[0] * p[3] / 255, p[1] = p[1] * p[3] / 255, p[2] = p[2] * p[3] / 255;
    }
    return im;
}
static cg_image *image_from_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    cg_image *im = NULL;
    if (b && fread(b, 1, n, f) == (size_t)n)
        im = image_from_png(b, n);
    fclose(f);
    free(b);
    return im;
}
// Snapshot of a context as a premultiplied RGBA image (top row first).
static cg_image *cg_BitmapContextCreateImage(cg_ctx *c) {
    if (!c)
        return NULL;
    cg_image *im = image_new(c->w, c->h);
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) {
            const uint8_t *p = c->data + (size_t)y * c->bpr + (size_t)x * c->bpp;
            uint8_t *o = im->px + ((size_t)y * c->w + x) * 4;
            if (c->bpp == 1) {
                if (c->alpha_only)
                    o[0] = o[1] = o[2] = 0, o[3] = p[0];
                else
                    o[0] = o[1] = o[2] = p[0], o[3] = 255;
            } else {
                o[0] = p[c->ri], o[1] = p[c->gi], o[2] = p[c->bi], o[3] = c->ai >= 0 ? p[c->ai] : 255;
            }
        }
    return im;
}
// rect in image pixels, origin top-left
SOFTFP static cg_image *cg_ImageCreateWithImageInRect(cg_image *src, float x, float y, float w, float h) {
    if (!image_w(src))
        return NULL;
    int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > src->w)
        x1 = src->w;
    if (y1 > src->h)
        y1 = src->h;
    if (x1 <= x0 || y1 <= y0)
        return NULL;
    cg_image *im = image_new(x1 - x0, y1 - y0);
    for (int r = 0; r < im->h; r++)
        memcpy(im->px + (size_t)r * im->w * 4, src->px + ((size_t)(y0 + r) * src->w + x0) * 4, (size_t)im->w * 4);
    return im;
}

// Draws img into the user-space rect; uikit = 1 puts the image's top row at the rect's minimum y (UIImage
// drawing in a flipped UIKit context), 0 at its maximum y (CGContextDrawImage).
static void draw_image(cg_ctx *c, float rx, float ry, float rw, float rh, cg_image *im, int uikit, float alpha) {
    if (!c || !image_w(im) || rw == 0 || rh == 0)
        return;
    float xs[4], ys[4];
    to_px(c, rx, ry, &xs[0], &ys[0]);
    to_px(c, rx + rw, ry, &xs[1], &ys[1]);
    to_px(c, rx + rw, ry + rh, &xs[2], &ys[2]);
    to_px(c, rx, ry + rh, &xs[3], &ys[3]);
    float fx0 = 1e9f, fx1 = -1e9f, fy0 = 1e9f, fy1 = -1e9f;
    for (int i = 0; i < 4; i++)
        fx0 = fminf(fx0, xs[i]), fx1 = fmaxf(fx1, xs[i]), fy0 = fminf(fy0, ys[i]), fy1 = fmaxf(fy1, ys[i]);
    int x0 = (int)floorf(fx0), x1 = (int)ceilf(fx1), y0 = (int)floorf(fy0), y1 = (int)ceilf(fy1);
    if (x0 < c->gs.cx0)
        x0 = c->gs.cx0;
    if (y0 < c->gs.cy0)
        y0 = c->gs.cy0;
    if (x1 > c->gs.cx1)
        x1 = c->gs.cx1;
    if (y1 > c->gs.cy1)
        y1 = c->gs.cy1;
    affine inv = px_to_user(c);
    float ga = c->gs.alpha * alpha;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            float ux, uy;
            aff_apply(inv, x + 0.5f, y + 0.5f, &ux, &uy);
            float u = (ux - rx) / rw, v = uikit ? (uy - ry) / rh : (ry + rh - uy) / rh;
            if (u < 0 || u >= 1 || v < 0 || v >= 1)
                continue;
            int sx = (int)(u * im->w), sy = (int)(v * im->h);
            const uint8_t *p = im->px + ((size_t)sy * im->w + sx) * 4;
            if (!p[3] && c->gs.blend == BLEND_NORMAL)
                continue;
            float s[4] = {p[0] / 255.0f * ga, p[1] / 255.0f * ga, p[2] / 255.0f * ga, p[3] / 255.0f * ga};
            blend_px(c, x, y, s, c->gs.blend == BLEND_COPY ? BLEND_COPY : BLEND_NORMAL);
        }
}
SOFTFP static void cg_DrawImage(cg_ctx *c, float x, float y, float w, float h, cg_image *im) {
    draw_image(c, x, y, w, h, im, 0, 1.0f);
}

// ---------------------------------------------------------------- gradients

static cg_gradient *cg_GradientCreateWithColorComponents(void *cs, const float *comps, const float *locs, uint32_t n) {
    if (!comps || !n)
        return NULL;
    cg_gradient *g = calloc(1, sizeof(*g));
    int nc = cs == CS_GRAY ? 2 : 4;
    g->n = n;
    g->rgba = malloc(n * 4 * sizeof(float));
    g->loc = malloc(n * sizeof(float));
    for (uint32_t i = 0; i < n; i++) {
        if (nc == 2)
            g->rgba[4 * i] = g->rgba[4 * i + 1] = g->rgba[4 * i + 2] = comps[2 * i], g->rgba[4 * i + 3] = comps[2 * i + 1];
        else
            memcpy(g->rgba + 4 * i, comps + 4 * i, 16);
        g->loc[i] = locs ? locs[i] : (n > 1 ? (float)i / (n - 1) : 0);
    }
    return g;
}
static void cg_GradientRelease(cg_gradient *g) {
    if (g) {
        free(g->rgba);
        free(g->loc);
        free(g);
    }
}
static void gradient_color(cg_gradient *g, float t, float *out) {
    if (t <= g->loc[0]) {
        memcpy(out, g->rgba, 16);
        return;
    }
    for (int i = 1; i < g->n; i++)
        if (t <= g->loc[i]) {
            float k = (t - g->loc[i - 1]) / fmaxf(g->loc[i] - g->loc[i - 1], 1e-6f);
            for (int j = 0; j < 4; j++)
                out[j] = g->rgba[4 * (i - 1) + j] * (1 - k) + g->rgba[4 * i + j] * k;
            return;
        }
    memcpy(out, g->rgba + 4 * (g->n - 1), 16);
}
// options: kCGGradientDrawsBeforeStartLocation 1, kCGGradientDrawsAfterEndLocation 2
SOFTFP static void cg_DrawLinearGradient(cg_ctx *c, cg_gradient *g, float sx, float sy, float ex, float ey, int opts) {
    if (!c || !g)
        return;
    affine inv = px_to_user(c);
    float dx = ex - sx, dy = ey - sy, l2 = dx * dx + dy * dy;
    if (l2 < 1e-9f)
        return;
    for (int y = c->gs.cy0; y < c->gs.cy1; y++)
        for (int x = c->gs.cx0; x < c->gs.cx1; x++) {
            float ux, uy;
            aff_apply(inv, x + 0.5f, y + 0.5f, &ux, &uy);
            float t = ((ux - sx) * dx + (uy - sy) * dy) / l2;
            if ((t < 0 && !(opts & 1)) || (t > 1 && !(opts & 2)))
                continue;
            float col[4];
            gradient_color(g, t < 0 ? 0 : t > 1 ? 1 : t, col);
            blend_color_cov(c, x, y, col, 1.0f);
        }
}

// ---------------------------------------------------------------- CGColor

static cg_color *cg_ColorCreate(void *cs, const float *v) {
    cg_color *c = (cg_color *)class_createInstance(CLS("UIColor"));
    if (v) {
        if (cs == CS_GRAY)
            c->r = c->g = c->b = v[0], c->a = v[1];
        else
            c->r = v[0], c->g = v[1], c->b = v[2], c->a = v[3];
    }
    return c;
}
static const float *cg_ColorGetComponents(cg_color *c) { return c ? &c->r : NULL; }
static uint32_t cg_ColorGetNumberOfComponents(cg_color *c) { return 4; }
static cg_color *cg_ColorRetain(cg_color *c) { return c; }
static void *cg_ColorGetColorSpace(cg_color *c) { return CS_RGB; }
SOFTFP static float cg_ColorGetAlpha(cg_color *c) { return c ? c->a : 0; }

// ---------------------------------------------------------------- CGDataProvider / CGFont

typedef struct {
    uint32_t version;
    void *getBytes, *skipForward, *rewind, *releaseInfo;
} seq_callbacks;

static cg_provider *cg_DataProviderCreateSequential(void *info, const seq_callbacks *cb) {
    if (!cb || !cb->getBytes)
        return NULL;
    cg_provider *p = calloc(1, sizeof(*p));
    uint32_t cap = 65536;
    p->data = malloc(cap);
    for (;;) {
        if (p->len + 65536 > cap) {
            cap *= 2;
            p->data = realloc(p->data, cap);
        }
        uint32_t n = call_guest(cb->getBytes, (uint32_t)info, (uint32_t)(p->data + p->len), 65536, 0);
        if (!n || n > 65536)
            break;
        p->len += n;
        if (p->len > (64u << 20))
            break;
    }
    if (cb->releaseInfo)
        call_guest(cb->releaseInfo, (uint32_t)info, 0, 0, 0);
    return p;
}
static cg_provider *cg_DataProviderCreateWithData(void *info, const void *data, uint32_t len, void *release) {
    cg_provider *p = calloc(1, sizeof(*p));
    p->data = malloc(len ? len : 1);
    memcpy(p->data, data, len);
    p->len = len;
    if (release)
        call_guest(release, (uint32_t)info, (uint32_t)data, len, 0);
    return p;
}
static cg_provider *cg_DataProviderCreateWithCFData(id d) {
    if (!d)
        return NULL;
    const void *b = (const void *)msg(d, "bytes");
    uint32_t n = msg(d, "length");
    return cg_DataProviderCreateWithData(NULL, b, n, NULL);
}
static void cg_DataProviderRelease(cg_provider *p) {
    if (p) {
        free(p->data);
        free(p);
    }
}
static cg_provider *cg_DataProviderRetain(cg_provider *p) { return p; }

static cg_image *cg_ImageCreateWithPNGDataProvider(cg_provider *p, const float *decode, int interp, int intent) {
    return p ? image_from_png(p->data, p->len) : NULL;
}

static cg_font *font_create(cg_provider *p);
static cg_font *cg_FontCreateWithDataProvider(cg_provider *p) {
    cg_text_lock();
    cg_font *f = font_create(p);
    cg_text_unlock();
    return f;
}
static cg_font *font_create(cg_provider *p) {
    if (!p || !p->len)
        return NULL;
    if (!ft_ready) {
        if (FT_Init_FreeType(&ftlib)) {
            l_error("CGFont: FreeType init failed");
            return NULL;
        }
        ft_ready = 1;
    }
    cg_font *f = calloc(1, sizeof(*f));
    f->data = malloc(p->len);
    memcpy(f->data, p->data, p->len);
    if (FT_New_Memory_Face(ftlib, f->data, p->len, 0, &f->face)) {
        l_warn("CGFont: unsupported font data (%u bytes)", (unsigned)p->len);
        free(f->data);
        free(f);
        return NULL;
    }
    l_info("CGFont: %s %s, %d units/em", f->face->family_name ? f->face->family_name : "?",
           f->face->style_name ? f->face->style_name : "", f->face->units_per_EM);
    return f;
}
static cg_font *cg_FontRetain(cg_font *f) { return f; }
static void cg_FontRelease(cg_font *f) { (void)f; } // fonts live for the whole run (glyph cache keys)
static int cg_FontGetUnitsPerEm(cg_font *f) { return f ? f->face->units_per_EM : 1000; }
static int cg_FontGetAscent(cg_font *f) { return f ? f->face->ascender : 800; }
static int cg_FontGetDescent(cg_font *f) { return f ? f->face->descender : -200; }
static int cg_FontGetLeading(cg_font *f) {
    if (!f)
        return 0;
    int l = f->face->height - (f->face->ascender - f->face->descender);
    return l > 0 ? l : 0;
}
static int cg_FontGetCapHeight(cg_font *f) { return f ? f->face->ascender * 7 / 10 : 700; }
static int cg_FontGetXHeight(cg_font *f) { return f ? f->face->ascender / 2 : 500; }
static int cg_FontGetGlyphAdvances(cg_font *f, const uint16_t *g, uint32_t n, int *adv) {
    if (!f || !g || !adv)
        return 0;
    cg_text_lock();
    for (uint32_t i = 0; i < n; i++) {
        FT_Fixed a = 0;
        FT_Get_Advance(f->face, g[i], FT_LOAD_NO_SCALE, &a);
        adv[i] = (int)a;
    }
    cg_text_unlock();
    return 1;
}
static uint16_t cg_FontGetGlyphWithGlyphName(cg_font *f, id name) {
    return f ? (uint16_t)FT_Get_Name_Index(f->face, (char *)ns_cstr(name)) : 0;
}

// glyph cache: (face, pixel size, glyph index)
typedef struct {
    FT_Face face;
    uint32_t key; // size << 16 | glyph
    int16_t left, top;
    uint16_t w, h;
    uint8_t *bmp;
} cg_glyph;
#define CG_GLYPHS 2048
static cg_glyph gcache[CG_GLYPHS];

static const cg_glyph *glyph_get(cg_font *f, int size, uint16_t gid) {
    uint32_t key = (uint32_t)size << 16 | gid;
    uint32_t h = (key * 2654435761u ^ (uint32_t)(uintptr_t)f->face) % CG_GLYPHS;
    cg_glyph *g = &gcache[h];
    if (g->face == f->face && g->key == key)
        return g;
    free(g->bmp);
    memset(g, 0, sizeof(*g));
    g->face = f->face, g->key = key;
    FT_Set_Pixel_Sizes(f->face, 0, size);
    if (FT_Load_Glyph(f->face, gid, FT_LOAD_RENDER) == 0) {
        FT_GlyphSlot s = f->face->glyph;
        g->left = s->bitmap_left, g->top = s->bitmap_top;
        g->w = s->bitmap.width, g->h = s->bitmap.rows;
        g->bmp = malloc((size_t)g->w * g->h + 1);
        for (int y = 0; y < g->h; y++)
            memcpy(g->bmp + y * g->w, s->bitmap.buffer + y * s->bitmap.pitch, g->w);
    }
    return g;
}

// Text rendering matrix = text matrix (linear part) then CTM; glyphs are placed in text space (y up).
static void show_glyphs(cg_ctx *c, float x, float y, const uint16_t *glyphs, uint32_t n);
SOFTFP static void cg_ShowGlyphsAtPoint(cg_ctx *c, float x, float y, const uint16_t *glyphs, uint32_t n) {
    if (!c || !glyphs || !c->gs.font || c->gs.text_mode == 3)
        return;
    cg_text_lock();
    show_glyphs(c, x, y, glyphs, n);
    cg_text_unlock();
}
static void show_glyphs(cg_ctx *c, float x, float y, const uint16_t *glyphs, uint32_t n) {
    cg_font *f = c->gs.font;
    affine tm = c->gs.text_matrix;
    tm.tx = tm.ty = 0;
    affine m = aff_mul(tm, c->gs.ctm);
    float scale = sqrtf(fabsf(m.a * m.d - m.b * m.c));
    int px = (int)(c->gs.font_size * scale + 0.5f);
    if (px < 1)
        px = 1;
    if (px > 256)
        px = 256;
    float k = c->gs.font_size / px; // glyph pixels -> text space units
    float units = f->face->units_per_EM ? f->face->units_per_EM : 1000;
    float pen = 0;
    for (uint32_t i = 0; i < n; i++) {
        const cg_glyph *g = glyph_get(f, px, glyphs[i]);
        for (int gy = 0; gy < g->h; gy++)
            for (int gx = 0; gx < g->w; gx++) {
                uint8_t v = g->bmp[gy * g->w + gx];
                if (!v)
                    continue;
                float tx = (g->left + gx + 0.5f) * k + pen, ty = (g->top - gy - 0.5f) * k;
                float ux, uy;
                aff_apply(tm, tx, ty, &ux, &uy);
                cg_plot_user(c, ux + x, uy + y, v);
            }
        FT_Fixed a = 0;
        FT_Get_Advance(f->face, glyphs[i], FT_LOAD_NO_SCALE, &a);
        pen += a / units * c->gs.font_size;
    }
}
SOFTFP static void cg_ShowGlyphsAtPositions(cg_ctx *c, const uint16_t *glyphs, const float *pos, uint32_t n) {
    for (uint32_t i = 0; c && glyphs && pos && i < n; i++)
        cg_ShowGlyphsAtPoint(c, pos[2 * i], pos[2 * i + 1], glyphs + i, 1);
}

// ---------------------------------------------------------------- CGRect / CGAffineTransform helpers

SOFTFP static float r_width(float x, float y, float w, float h) { return fabsf(w); }
SOFTFP static float r_height(float x, float y, float w, float h) { return fabsf(h); }
SOFTFP static float r_minx(float x, float y, float w, float h) { return w < 0 ? x + w : x; }
SOFTFP static float r_miny(float x, float y, float w, float h) { return h < 0 ? y + h : y; }
SOFTFP static float r_maxx(float x, float y, float w, float h) { return w < 0 ? x : x + w; }
SOFTFP static float r_maxy(float x, float y, float w, float h) { return h < 0 ? y : y + h; }
SOFTFP static float r_midx(float x, float y, float w, float h) { return x + w / 2; }
SOFTFP static float r_midy(float x, float y, float w, float h) { return y + h / 2; }
SOFTFP static int r_contains(float x, float y, float w, float h, float px, float py) {
    return px >= r_minx(x, y, w, h) && px < r_maxx(x, y, w, h) && py >= r_miny(x, y, w, h) && py < r_maxy(x, y, w, h);
}
SOFTFP static int r_equal(float x, float y, float w, float h, float x2, float y2, float w2, float h2) {
    return x == x2 && y == y2 && w == w2 && h == h2;
}
SOFTFP static int r_intersects(float x, float y, float w, float h, float x2, float y2, float w2, float h2) {
    return r_minx(x, y, w, h) < r_maxx(x2, y2, w2, h2) && r_minx(x2, y2, w2, h2) < r_maxx(x, y, w, h) &&
           r_miny(x, y, w, h) < r_maxy(x2, y2, w2, h2) && r_miny(x2, y2, w2, h2) < r_maxy(x, y, w, h);
}
SOFTFP static void r_inset(float *ret, float x, float y, float w, float h, float dx, float dy) {
    ret[0] = x + dx, ret[1] = y + dy, ret[2] = w - 2 * dx, ret[3] = h - 2 * dy;
}
SOFTFP static void r_offset(float *ret, float x, float y, float w, float h, float dx, float dy) {
    ret[0] = x + dx, ret[1] = y + dy, ret[2] = w, ret[3] = h;
}
SOFTFP static int r_isempty(float x, float y, float w, float h) { return w == 0 || h == 0; }

static void put_aff(float *ret, affine t) {
    ret[0] = t.a, ret[1] = t.b, ret[2] = t.c, ret[3] = t.d, ret[4] = t.tx, ret[5] = t.ty;
}
SOFTFP static void at_make(float *ret, float a, float b, float c, float d, float tx, float ty) {
    put_aff(ret, (affine){a, b, c, d, tx, ty});
}
SOFTFP static void at_makeScale(float *ret, float sx, float sy) { put_aff(ret, (affine){sx, 0, 0, sy, 0, 0}); }
SOFTFP static void at_makeTranslation(float *ret, float tx, float ty) { put_aff(ret, (affine){1, 0, 0, 1, tx, ty}); }
SOFTFP static void at_makeRotation(float *ret, float a) { put_aff(ret, (affine){cosf(a), sinf(a), -sinf(a), cosf(a), 0, 0}); }
SOFTFP static void at_translate(float *ret, float a, float b, float c, float d, float tx, float ty, float x, float y) {
    put_aff(ret, aff_mul((affine){1, 0, 0, 1, x, y}, (affine){a, b, c, d, tx, ty}));
}
SOFTFP static void at_scale(float *ret, float a, float b, float c, float d, float tx, float ty, float sx, float sy) {
    put_aff(ret, aff_mul((affine){sx, 0, 0, sy, 0, 0}, (affine){a, b, c, d, tx, ty}));
}
SOFTFP static void at_rotate(float *ret, float a, float b, float c, float d, float tx, float ty, float ang) {
    put_aff(ret, aff_mul((affine){cosf(ang), sinf(ang), -sinf(ang), cosf(ang), 0, 0}, (affine){a, b, c, d, tx, ty}));
}
SOFTFP static void at_invert(float *ret, float a, float b, float c, float d, float tx, float ty) {
    put_aff(ret, aff_invert((affine){a, b, c, d, tx, ty}));
}
// CGAffineTransformConcat(t1, t2): t1 then t2. t1 in r1-r3 + stack, t2 on the stack.
SOFTFP static void at_concat(float *ret, float a, float b, float c, float d, float tx, float ty, float a2, float b2,
                             float c2, float d2, float tx2, float ty2) {
    put_aff(ret, aff_mul((affine){a, b, c, d, tx, ty}, (affine){a2, b2, c2, d2, tx2, ty2}));
}
// CGPointApplyAffineTransform(point, t) -> CGPoint (8 bytes: returned through r0 on iOS)
SOFTFP static void at_applyPoint(float *ret, float x, float y, float a, float b, float c, float d, float tx, float ty) {
    aff_apply((affine){a, b, c, d, tx, ty}, x, y, &ret[0], &ret[1]);
}

// ---------------------------------------------------------------- UIGraphics

static void ui_PushContext(cg_ctx *c) {
    if (nctx < 16)
        ctx_stack[nctx++] = c;
}
static void ui_PopContext(void) {
    if (nctx)
        nctx--;
}
static cg_ctx *ui_GetCurrentContext(void) { return cg_current(); }
// UIGraphicsBeginImageContext(CGSize): RGBA premultiplied, UIKit (flipped) coordinates
SOFTFP static void ui_BeginImageContextScale(float w, float h, int opaque, float scale) {
    if (scale <= 0)
        scale = 1;
    int iw = (int)ceilf(w * scale), ih = (int)ceilf(h * scale);
    if (iw < 1)
        iw = 1;
    if (ih < 1)
        ih = 1;
    cg_ctx *c = ctx_new(NULL, iw, ih, iw * 4, CS_RGB, 1);
    c->gs.ctm = (affine){scale, 0, 0, -scale, 0, (float)ih};
    ui_PushContext(c);
}
SOFTFP static void ui_BeginImageContext(float w, float h) { ui_BeginImageContextScale(w, h, 0, 1); }
static id uiimage_with(cg_image *im, float scale);
static id ui_GetImageFromCurrentImageContext(void) {
    cg_ctx *c = cg_current();
    return c ? uiimage_with(cg_BitmapContextCreateImage(c), 1) : NULL;
}
static void ui_EndImageContext(void) {
    cg_ctx *c = cg_current();
    ui_PopContext();
    ctx_free(c);
}
SOFTFP static void ui_RectFill(float x, float y, float w, float h) { cg_FillRect(cg_current(), x, y, w, h); }

// ---------------------------------------------------------------- UIImage

typedef struct {
    objc_class *isa;
    cg_image *img;
    float scale;
} ui_image;

static id uiimage_with(cg_image *im, float scale) {
    if (!im)
        return NULL;
    ui_image *u = (ui_image *)class_createInstance(CLS("UIImage"));
    u->img = im;
    u->scale = scale > 0 ? scale : 1;
    return u;
}
static cg_image *load_named(const char *name) {
    char p[512];
    const char *dot = strrchr(name, '.');
    const char *dirs[] = {"", "res/"};
    for (int d = 0; d < 2; d++) {
        snprintf(p, sizeof(p), BUNDLE_PATH "%s%s%s", dirs[d], name, dot ? "" : ".png");
        cg_image *im = image_from_file(p);
        if (im)
            return im;
    }
    return NULL;
}
static id im_imageNamed(id cls, SEL s, id name) {
    static struct {
        char *n;
        id img;
    } cache[256];
    static int ncache;
    const char *n = ns_cstr(name);
    for (int i = 0; i < ncache; i++)
        if (!strcmp(cache[i].n, n))
            return cache[i].img;
    id r = uiimage_with(load_named(n), 1);
    if (!r)
        l_warn("UIImage imageNamed:%s not found", n);
    else if (ncache < 256)
        cache[ncache].n = strdup(n), cache[ncache++].img = r;
    return r;
}
static id im_imageWithContentsOfFile(id cls, SEL s, id path) { return uiimage_with(image_from_file(ns_cstr(path)), 1); }
static id im_imageWithData(id cls, SEL s, id data) {
    if (!data)
        return NULL;
    return uiimage_with(image_from_png((const uint8_t *)msg(data, "bytes"), msg(data, "length")), 1);
}
static id im_imageWithCGImage(id cls, SEL s, cg_image *im) { return uiimage_with(im, 1); }
SOFTFP static id im_imageWithCGImageScale(id cls, SEL s, cg_image *im, float scale, int orient) {
    return uiimage_with(im, scale);
}
static id im_initWithContentsOfFile(ui_image *u, SEL s, id path) {
    u->img = image_from_file(ns_cstr(path));
    u->scale = 1;
    return u->img ? (id)u : NULL;
}
static id im_initWithData(ui_image *u, SEL s, id data) {
    u->img = data ? image_from_png((const uint8_t *)msg(data, "bytes"), msg(data, "length")) : NULL;
    u->scale = 1;
    return u->img ? (id)u : NULL;
}
static id im_initWithCGImage(ui_image *u, SEL s, cg_image *im) {
    u->img = im;
    u->scale = 1;
    return u;
}
static cg_image *im_CGImage(ui_image *u, SEL s) { return u->img; }
static void im_size(CGSize *ret, ui_image *u, SEL s) {
    ret->w = image_w(u->img) / u->scale;
    ret->h = image_h(u->img) / u->scale;
}
SOFTFP static float im_scale(ui_image *u, SEL s) { return u->scale; }
static int im_orientation(ui_image *u, SEL s) { return 0; }
SOFTFP static void im_drawInRect(ui_image *u, SEL s, float x, float y, float w, float h) {
    draw_image(cg_current(), x, y, w, h, u->img, 1, 1.0f);
}
SOFTFP static void im_drawInRectBlend(ui_image *u, SEL s, float x, float y, float w, float h, int mode, float a) {
    cg_ctx *c = cg_current();
    if (!c)
        return;
    int b = c->gs.blend;
    cg_SetBlendMode(c, mode);
    draw_image(c, x, y, w, h, u->img, 1, a);
    c->gs.blend = b;
}
SOFTFP static void im_drawAtPoint(ui_image *u, SEL s, float x, float y) {
    draw_image(cg_current(), x, y, image_w(u->img) / u->scale, image_h(u->img) / u->scale, u->img, 1, 1.0f);
}
SOFTFP static void im_drawAtPointBlend(ui_image *u, SEL s, float x, float y, int mode, float a) {
    im_drawInRectBlend(u, s, x, y, image_w(u->img) / u->scale, image_h(u->img) / u->scale, mode, a);
}
static id im_self2(id self, SEL s, int a, int b) { return self; }

static const host_method uiimage_i[] = {
    {"initWithContentsOfFile:", im_initWithContentsOfFile}, {"initWithData:", im_initWithData},
    {"initWithCGImage:", im_initWithCGImage}, {"CGImage", im_CGImage}, {"size", im_size}, {"scale", im_scale},
    {"imageOrientation", im_orientation}, {"drawInRect:", im_drawInRect},
    {"drawInRect:blendMode:alpha:", im_drawInRectBlend}, {"drawAtPoint:", im_drawAtPoint},
    {"drawAtPoint:blendMode:alpha:", im_drawAtPointBlend},
    {"stretchableImageWithLeftCapWidth:topCapHeight:", im_self2}, {NULL, NULL}};
static const host_method uiimage_c[] = {
    {"imageNamed:", im_imageNamed}, {"imageWithContentsOfFile:", im_imageWithContentsOfFile},
    {"imageWithData:", im_imageWithData}, {"imageWithCGImage:", im_imageWithCGImage},
    {"imageWithCGImage:scale:orientation:", im_imageWithCGImageScale}, {NULL, NULL}};

// UIColor -set / -setFill / -setStroke draw with the current UIKit context
typedef struct {
    objc_class *isa;
    float r, g, b, a;
} ui_color_layout;
static void col_set(ui_color_layout *col, SEL s) {
    cg_ctx *c = cg_current();
    if (c) {
        memcpy(c->gs.fill, &col->r, 16);
        memcpy(c->gs.stroke, &col->r, 16);
    }
}
static void col_setFill(ui_color_layout *col, SEL s) {
    cg_ctx *c = cg_current();
    if (c)
        memcpy(c->gs.fill, &col->r, 16);
}
static void col_setStroke(ui_color_layout *col, SEL s) {
    cg_ctx *c = cg_current();
    if (c)
        memcpy(c->gs.stroke, &col->r, 16);
}
static const host_method uicolor_draw_i[] = {
    {"set", col_set}, {"setFill", col_setFill}, {"setStroke", col_setStroke}, {NULL, NULL}};

const host_class_def cg_classes[] = {
    {"UIImage", "NSObject", sizeof(ui_image), uiimage_i, uiimage_c},
    {"UIColor", NULL, HOST_CATEGORY, uicolor_draw_i, NULL},
    {NULL}};

// UIImagePNGRepresentation: PNG-encodes the image (also used for UIImageJPEGRepresentation)
id ns_data(const void *b, uint32_t n);
static id ui_ImagePNGRepresentation(ui_image *u) {
    if (!u || !image_w(u->img))
        return NULL;
    cg_image *im = u->img;
    size_t npx = (size_t)im->w * im->h;
    uint8_t *straight = malloc(npx * 4);
    for (size_t i = 0; i < npx; i++) {
        const uint8_t *p = im->px + i * 4;
        uint8_t *o = straight + i * 4;
        o[3] = p[3];
        for (int k = 0; k < 3; k++)
            o[k] = p[3] ? (uint8_t)(p[k] * 255 / p[3]) : 0;
    }
    png_image pi;
    memset(&pi, 0, sizeof(pi));
    pi.version = PNG_IMAGE_VERSION;
    pi.width = im->w, pi.height = im->h, pi.format = PNG_FORMAT_RGBA;
    png_alloc_size_t size = 0;
    id r = NULL;
    if (png_image_write_to_memory(&pi, NULL, &size, 0, straight, 0, NULL) && size) {
        void *buf = malloc(size);
        if (png_image_write_to_memory(&pi, buf, &size, 0, straight, 0, NULL))
            r = ns_data(buf, size);
        free(buf);
    }
    free(straight);
    return r;
}
SOFTFP static id ui_ImageJPEGRepresentation(ui_image *u, float q) { return ui_ImagePNGRepresentation(u); }

static uint32_t cg_ImageGetWidth(cg_image *im) { return image_w(im); }
static uint32_t cg_ImageGetHeight(cg_image *im) { return image_h(im); }
static uint32_t cg_ImageGetBitsPerComponent(cg_image *im) { return 8; }
static uint32_t cg_ImageGetBytesPerRow(cg_image *im) { return image_w(im) * 4; }
static uint32_t cg_ImageGetBitsPerPixel(cg_image *im) { return 32; }
static uint32_t cg_ImageGetAlphaInfo(cg_image *im) { return 1; } // kCGImageAlphaPremultipliedLast (RGBA)
static void *cg_ImageGetColorSpace(cg_image *im) { return CS_RGB; }
SOFTFP static int at_isIdentity(float a, float b, float c, float d, float tx, float ty) {
    return a == 1.0f && b == 0.0f && c == 0.0f && d == 1.0f && tx == 0.0f && ty == 0.0f;
}
static void *cg_BitmapContextGetData(cg_ctx *c) { return c ? c->data : NULL; }
static uint32_t cg_BitmapContextGetWidth(cg_ctx *c) { return c ? c->w : 0; }
static uint32_t cg_BitmapContextGetHeight(cg_ctx *c) { return c ? c->h : 0; }
static uint32_t cg_BitmapContextGetBytesPerRow(cg_ctx *c) { return c ? c->bpr : 0; }

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
const import_entry cg_imports[] = {
    // contexts and state
    F(CGBitmapContextCreate, cg_BitmapContextCreate), F(CGBitmapContextCreateImage, cg_BitmapContextCreateImage),
    F(CGBitmapContextGetData, cg_BitmapContextGetData), F(CGBitmapContextGetWidth, cg_BitmapContextGetWidth),
    F(CGBitmapContextGetHeight, cg_BitmapContextGetHeight),
    F(CGBitmapContextGetBytesPerRow, cg_BitmapContextGetBytesPerRow), F(CGContextRelease, cg_ContextRelease),
    F(CGContextRetain, cg_ContextRetain), F(CGContextSaveGState, cg_SaveGState),
    F(CGContextRestoreGState, cg_RestoreGState), F(CGContextTranslateCTM, cg_TranslateCTM),
    F(CGContextScaleCTM, cg_ScaleCTM), F(CGContextRotateCTM, cg_RotateCTM), F(CGContextConcatCTM, cg_ConcatCTM),
    F(CGContextSetRGBFillColor, cg_SetRGBFillColor), F(CGContextSetRGBStrokeColor, cg_SetRGBStrokeColor),
    F(CGContextSetGrayFillColor, cg_SetGrayFillColor), F(CGContextSetGrayStrokeColor, cg_SetGrayStrokeColor),
    F(CGContextSetFillColor, cg_SetFillColor), F(CGContextSetStrokeColor, cg_SetStrokeColor),
    F(CGContextSetFillColorWithColor, cg_SetFillColorWithColor),
    F(CGContextSetStrokeColorWithColor, cg_SetStrokeColorWithColor), F(CGContextSetFillColorSpace, cg_noop),
    F(CGContextSetStrokeColorSpace, cg_noop), F(CGContextSetLineWidth, cg_SetLineWidth),
    F(CGContextSetAlpha, cg_SetAlpha), F(CGContextSetBlendMode, cg_SetBlendMode),
    F(CGContextSetAllowsAntialiasing, cg_noop), F(CGContextSetShouldAntialias, cg_noop),
    F(CGContextSetInterpolationQuality, cg_noop), F(CGContextSetShadowWithColor, cg_noop),
    F(CGContextSetShadow, cg_noop), F(CGContextSetLineCap, cg_noop), F(CGContextSetLineJoin, cg_noop),
    F(CGContextSetTextDrawingMode, cg_SetTextDrawingMode), F(CGContextSetTextMatrix, cg_SetTextMatrix),
    F(CGContextSetFont, cg_SetFont), F(CGContextSetFontSize, cg_SetFontSize),
    F(CGContextShowGlyphsAtPoint, cg_ShowGlyphsAtPoint), F(CGContextShowGlyphsAtPositions, cg_ShowGlyphsAtPositions),
    F(CGContextClipToRect, cg_ClipToRect), F(CGContextFlush, cg_noop), F(CGContextSynchronize, cg_noop),
    // paths
    F(CGContextBeginPath, cg_BeginPath), F(CGContextMoveToPoint, cg_MoveToPoint),
    F(CGContextAddLineToPoint, cg_AddLineToPoint), F(CGContextAddCurveToPoint, cg_AddCurveToPoint),
    F(CGContextAddQuadCurveToPoint, cg_AddQuadCurveToPoint), F(CGContextAddArcToPoint, cg_AddArcToPoint),
    F(CGContextAddArc, cg_AddArc), F(CGContextAddRect, cg_AddRect), F(CGContextAddEllipseInRect, cg_AddEllipseInRect),
    F(CGContextClosePath, cg_ClosePath), F(CGContextFillPath, cg_FillPath), F(CGContextEOFillPath, cg_FillPath),
    F(CGContextStrokePath, cg_StrokePath), F(CGContextDrawPath, cg_DrawPath), F(CGContextFillRect, cg_FillRect),
    F(CGContextClearRect, cg_ClearRect), F(CGContextStrokeRect, cg_StrokeRect),
    F(CGContextFillEllipseInRect, cg_FillEllipseInRect), F(CGContextStrokeEllipseInRect, cg_StrokeEllipseInRect),
    F(CGContextStrokeLineSegments, cg_StrokeLineSegments),
    // images, gradients, colors
    F(CGContextDrawImage, cg_DrawImage), F(CGImageCreateWithPNGDataProvider, cg_ImageCreateWithPNGDataProvider),
    F(CGImageCreateWithImageInRect, cg_ImageCreateWithImageInRect), F(CGImageGetWidth, cg_ImageGetWidth),
    F(CGImageGetHeight, cg_ImageGetHeight), F(CGImageGetBitsPerComponent, cg_ImageGetBitsPerComponent),
    F(CGImageGetBytesPerRow, cg_ImageGetBytesPerRow), F(CGImageGetBitsPerPixel, cg_ImageGetBitsPerPixel),
    F(CGImageGetAlphaInfo, cg_ImageGetAlphaInfo), F(CGImageGetColorSpace, cg_ImageGetColorSpace),
    F(CGAffineTransformIsIdentity, at_isIdentity), F(CGImageRetain, cg_ImageRetain),
    F(CGImageRelease, cg_ImageRelease), F(CGContextDrawLinearGradient, cg_DrawLinearGradient),
    F(CGGradientCreateWithColorComponents, cg_GradientCreateWithColorComponents),
    F(CGGradientRelease, cg_GradientRelease), F(CGColorSpaceCreateDeviceRGB, cg_ColorSpaceRGB),
    F(CGColorSpaceCreateDeviceGray, cg_ColorSpaceGray), F(CGColorSpaceRelease, cg_noop),
    F(CGColorCreate, cg_ColorCreate), F(CGColorGetComponents, cg_ColorGetComponents),
    F(CGColorGetNumberOfComponents, cg_ColorGetNumberOfComponents), F(CGColorRetain, cg_ColorRetain),
    F(CGColorRelease, cg_noop), F(CGColorGetColorSpace, cg_ColorGetColorSpace), F(CGColorGetAlpha, cg_ColorGetAlpha),
    // data providers and fonts
    F(CGDataProviderCreateSequential, cg_DataProviderCreateSequential),
    F(CGDataProviderCreateWithData, cg_DataProviderCreateWithData),
    F(CGDataProviderCreateWithCFData, cg_DataProviderCreateWithCFData), F(CGDataProviderRelease, cg_DataProviderRelease),
    F(CGDataProviderRetain, cg_DataProviderRetain), F(CGFontCreateWithDataProvider, cg_FontCreateWithDataProvider),
    F(CGFontRetain, cg_FontRetain), F(CGFontRelease, cg_FontRelease), F(CGFontGetUnitsPerEm, cg_FontGetUnitsPerEm),
    F(CGFontGetAscent, cg_FontGetAscent), F(CGFontGetDescent, cg_FontGetDescent), F(CGFontGetLeading, cg_FontGetLeading),
    F(CGFontGetCapHeight, cg_FontGetCapHeight), F(CGFontGetXHeight, cg_FontGetXHeight),
    F(CGFontGetGlyphAdvances, cg_FontGetGlyphAdvances), F(CGFontGetGlyphWithGlyphName, cg_FontGetGlyphWithGlyphName),
    // geometry
    F(CGRectGetWidth, r_width), F(CGRectGetHeight, r_height), F(CGRectGetMinX, r_minx), F(CGRectGetMinY, r_miny),
    F(CGRectGetMaxX, r_maxx), F(CGRectGetMaxY, r_maxy), F(CGRectGetMidX, r_midx), F(CGRectGetMidY, r_midy),
    F(CGRectContainsPoint, r_contains), F(CGRectEqualToRect, r_equal), F(CGRectIntersectsRect, r_intersects),
    F(CGRectInset, r_inset), F(CGRectOffset, r_offset), F(CGRectIsEmpty, r_isempty),
    F(CGAffineTransformMake, at_make), F(CGAffineTransformMakeScale, at_makeScale),
    F(CGAffineTransformMakeTranslation, at_makeTranslation), F(CGAffineTransformMakeRotation, at_makeRotation),
    F(CGAffineTransformTranslate, at_translate), F(CGAffineTransformScale, at_scale),
    F(CGAffineTransformRotate, at_rotate), F(CGAffineTransformInvert, at_invert),
    F(CGAffineTransformConcat, at_concat), F(CGPointApplyAffineTransform, at_applyPoint),
    // UIKit
    F(UIGraphicsPushContext, ui_PushContext), F(UIGraphicsPopContext, ui_PopContext),
    F(UIGraphicsGetCurrentContext, ui_GetCurrentContext), F(UIGraphicsBeginImageContext, ui_BeginImageContext),
    F(UIGraphicsBeginImageContextWithOptions, ui_BeginImageContextScale),
    F(UIGraphicsGetImageFromCurrentImageContext, ui_GetImageFromCurrentImageContext),
    F(UIGraphicsEndImageContext, ui_EndImageContext), F(UIRectFill, ui_RectFill),
    F(UIImagePNGRepresentation, ui_ImagePNGRepresentation), F(UIImageJPEGRepresentation, ui_ImageJPEGRepresentation),
};
const int cg_imports_count = sizeof(cg_imports) / sizeof(cg_imports[0]);
