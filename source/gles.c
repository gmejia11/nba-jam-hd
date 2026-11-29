/**
 * @file gles.c
 * @brief OpenGL ES 1.1 (+OES framebuffer objects) over vitaGL for iOS games.
 * @details EAGLView creates a framebuffer whose color renderbuffer gets its storage from the CAEAGLLayer
 *          (renderbufferStorage:fromDrawable:). That "drawable" renderbuffer is replaced by a 320x480 RGBA
 *          texture attached to the guest framebuffer; presentRenderbuffer: draws that texture rotated to
 *          landscape on the 960x544 screen. Every other FBO/renderbuffer call goes straight to vitaGL.
 *
 *          The game is softfp: GL entry points with float arguments get SOFTFP wrappers.
 */
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <stdio.h>
#include <vitaGL.h>
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>

#include "cpu.h"
#include "gles.h"
#include "hle.h"
#include "imports.h"
#include "log.h"

static pthread_mutex_t gl_mtx; // see "GL from several threads"
// GLES API of the game's context (EAGLContext initWithAPI:). 2 = the game's own GLSL shaders run on vitaGL; the
// GLES 1 emulation of texture unit 1 is then off (samplers need real units).
int gles_api = 1;
int gles_allow_es2;
// Hitch profiling (reported with slow frames): guest file I/O (darwin) and GLSL compiles in the frame
volatile uint32_t prof_io_us, prof_io_n, prof_sh_us, prof_sh_n;
// Frame profile (averaged into the PERF line): game update / draw callbacks (glkit.inc), vitaGL draw calls,
// present, GL wrapper calls, Objective-C messages, GL token traffic.
uint64_t prof_update_us, prof_display_us, prof_draw_us, prof_present_us;
uint32_t prof_gl_calls, prof_lock_slow, prof_yields, prof_restores, prof_draws;
extern volatile uint32_t prof_objc_msgs;
extern volatile uint32_t prof_io_main_us, prof_io_main_n; // set by patch.c for games whose GLES 2 renderer should be used
static GLuint es2_program;
static GLuint es2_bound[8]; // GLES 2: texture bound on each unit (main thread)
static SceUID gl_main_tid;

#ifdef GAME_LANDSCAPE_UI // iOS 8+ apps: the screen and the drawable are landscape, presented without rotation
#define FB_W 480
#define FB_H 320
#else
#define FB_W 320 // drawable size the game sees (iPhone portrait points)
#define FB_H 480
#endif
// Internal render scale: the screen framebuffer (and its depth buffer) are really RS times larger, and
// viewport/scissor rectangles on it are scaled. 1.7 = 544x816, one texel per Vita pixel after rotation.
// Render scale and screen mode come from DATA_PATH "config.txt" (see gles_load_config):
//   resolution=2.0   (1.0 = iPhone 320x480 ... 2.0 = 640x960, supersampled; 1.7 = 544x816)
//   screen=fill      (stretch to the whole 960x544) | original (3:2 with side bars)
// debug: log every GL matrix operation / draw of one frame (frame 900, debug mode)
static const void *trace_vptr;
static GLsizei trace_vstride;
static int trace_frame;
static int frames_now, first_copy_frame, auto_trace, small_vp_frame; // trace_frame.txt "-1": trace a few frames after the first glCopyTex*
// auto mode (trace_frame.txt "-1"): every frame is recorded into ring_buf; the frame holding the first
// glCopyTex* from the screen is dumped to the log at its present
static char *ring_buf;
static int ring_len, ring_dump;
#define RING_SIZE (256 * 1024)
#define TRACE_GL(...)                                                                                          \
    do {                                                                                                       \
        if (trace_frame == 2) {                                                                                \
            if (ring_len < RING_SIZE - 256) {                                                                  \
                ring_len += snprintf(ring_buf + ring_len, 256, __VA_ARGS__);                                   \
                ring_buf[ring_len++] = '\n';                                                                   \
            }                                                                                                  \
        } else if (trace_frame)                                                                                \
            l_info("GLTRACE " __VA_ARGS__);                                                                    \
    } while (0)

static float RS = 2.0f;
static int screen_fill = 1;
static int palette_native; // palette=native: keep vitaGL's GPU palettes (default: convert to RGBA)
static int core3_want = 1;  // core3=auto: use the 4th core when CapUnlocker allows it; off: never (cpu.c)
#define CORE3_HELP "# core3: auto (use the 4th CPU core if the CapUnlocker plugin is installed) or off\n"
#define TEX_W ((int)(FB_W * RS + 0.5f))
#define TEX_H ((int)(FB_H * RS + 0.5f))
#define SCR_W 960
#define SCR_H 544
#define DST_H SCR_H
#ifdef GAME_LANDSCAPE_UI
#define DST_W (screen_fill ? SCR_W : DST_H * FB_W / FB_H)
#else
#define DST_W (screen_fill ? SCR_W : DST_H * FB_H / FB_W)
#endif
#define DST_X ((SCR_W - DST_W) / 2)
int gles_dst_x(void) { return DST_X; }
int gles_dst_w(void) { return DST_W; }

static void gles_load_config(void) {
    FILE *f = fopen(DATA_PATH "config.txt", "r");
    if (!f) { // write the defaults so the user can find and edit them
        f = fopen(DATA_PATH "config.txt", "w");
        if (f) {
            fprintf(f, "# " GAME_NAME " - PS Vita\n"
                       "# screen: fill (whole 960x544, stretched if needed) or original (keep the game's aspect)\n"
                       "screen=fill\n"
                       "# resolution: internal render scale, 1.0 (iPhone size, fastest) .. 2.0 (sharpest)\n"
                       "resolution=2.0\n"
                       "# palette: rgba (convert palette textures, matches Vita3K) or native (GPU palettes)\n"
                       "palette=rgba\n" CORE3_HELP "core3=auto\n");
            fclose(f);
        }
        return;
    }
    char line[128], val[64];
    int has_palette = 0, has_core3 = 0;
    while (fgets(line, sizeof(line), f)) {
        float r;
        has_palette |= !strncmp(line, "palette=", 8);
        has_core3 |= !strncmp(line, "core3=", 6);
        if (sscanf(line, "screen=%63s", val) == 1)
            screen_fill = strcmp(val, "original") != 0;
        else if (sscanf(line, "resolution=%f", &r) == 1 && r >= 1.0f && r <= 2.0f)
            RS = r;
        else if (sscanf(line, "palette=%63s", val) == 1)
            palette_native = !strcmp(val, "native");
        else if (sscanf(line, "core3=%63s", val) == 1)
            core3_want = strcmp(val, "off") != 0;
    }
    fclose(f);
    // older config.txt files: append the options added since, keeping the user's values
    if (!has_palette) {
        f = fopen(DATA_PATH "config.txt", "a");
        if (f) {
            fprintf(f, "\n# palette: rgba (convert palette textures, matches Vita3K) or native (GPU palettes)\n"
                       "palette=rgba\n");
            fclose(f);
        }
    }
    if (!has_core3) {
        f = fopen(DATA_PATH "config.txt", "a");
        if (f) {
            fprintf(f, "\n" CORE3_HELP "core3=auto\n");
            fclose(f);
        }
    }
}

#define GL_RENDERBUFFER_WIDTH_OES 0x8D42
#define GL_RENDERBUFFER_HEIGHT_OES 0x8D43
#define GL_RENDERBUFFER_INTERNAL_FORMAT_OES 0x8D44
#define GL_FRAMEBUFFER_COMPLETE_OES 0x8CD5
#define GL_COLOR_ATTACHMENT0_OES 0x8CE0
#define GL_DEPTH_COMPONENT16_OES 0x81A5
#define GL_DEPTH_COMPONENT24_OES 0x81A6
#define GL_MAX_SAMPLES_APPLE 0x8D57

static GLuint screen_tex;          // backing texture of the drawable renderbuffer
static GLuint bound_fb, bound_rb;  // current OES bindings
static GLuint drawable_rb;         // renderbuffer that received renderbufferStorage:fromDrawable:
static GLuint screen_fb;           // framebuffer with the drawable as color attachment
static int frames;
static GLint game_vp[4] = {0, 0, FB_W, FB_H}, game_sc[4] = {0, 0, FB_W, FB_H};
volatile int gles_frames_presented;
extern volatile uint32_t cf_time_calls; // CFAbsoluteTimeGetCurrent calls (game frame limiter spins)
extern volatile uint64_t cf_spin_us;     // time the game spent in its frame limiter this frame

// ---- per-frame profiling (logged when a frame is slow)
static struct {
    uint32_t draws, verts, tex_uploads, tex_bytes, compressed;
    uint64_t gl_us; // time spent inside wrapped GL calls
} st;
static uint64_t last_present;

static inline uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
#define TIMED(call)                     \
    do {                                \
        if (!log_debug_mode) {          \
            call;                       \
            break;                      \
        }                               \
        uint64_t _t0 = now_us();        \
        call;                           \
        st.gl_us += now_us() - _t0;     \
    } while (0)

// ---- two-texture (multitexture) emulation (GL_ADD and GL_MODULATE on unit 1)
// vitaGL corrupts texture unit 0 whenever unit 1 is enabled (the car paint turns blue / black, even with a
// black texture on unit 1). The game only uses unit 1 for the car reflection with GL_ADD, so such draws
// are split in two passes: unit 0 alone, then the unit-1 texture alone added on top
// (glBlendFunc(GL_ONE, GL_ONE), same depth) -- which is exactly what GL_ADD computes for the colour.
typedef struct {
    GLint size;
    GLenum type;
    GLsizei stride;
    const void *ptr;
    GLuint vbo;
} texcoord_ptr;
static texcoord_ptr tc_ptr[2]; // last glTexCoordPointer per client texture unit (set in d_glTexCoordPointer)
// last vertex / color / normal pointers, restored after the loader draws its own quad in gles_present (some games
// set them once and keep drawing with them across frames)
static texcoord_ptr vtx_ptr, col_ptr, nrm_ptr;
static GLuint bound_tex_unit[2];
static GLuint cur_array_buf;
static GLuint cur_element_buf;
static int cur_active_unit, cur_client_unit;

static int tex2d_unit1; // GL_TEXTURE_2D enabled on unit 1 (tracked in d_glEnable / d_glDisable)
static int unit1_env = GL_MODULATE; // GL_TEXTURE_ENV_MODE of texture unit 1 (set in g_glTexEnvf)
static int env_active_unit(void) { return cur_active_unit; }
static int mt_active(void) {
    if (!tex2d_unit1 || !bound_tex_unit[1])
        return 0;
    if (unit1_env != GL_ADD && unit1_env != GL_MODULATE)
        return 0; // other combine modes: leave the draw alone
    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D); // pass 1: unit 0 only
    glActiveTexture(GL_TEXTURE0);
    return 1;
}

static void mt_second_pass(void (*draw)(const void *), const void *arg) {
    TRACE_GL("  multitexture 2nd pass (unit1 env 0x%X tex %u)", unit1_env, bound_tex_unit[1]);
    GLint src, dst, depth_func, env0, tex2d0;
    GLboolean depth_mask, blend, color_array;
    glGetIntegerv(GL_BLEND_SRC, &src);
    glGetIntegerv(GL_BLEND_DST, &dst);
    glGetIntegerv(GL_DEPTH_FUNC, &depth_func);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    blend = glIsEnabled(GL_BLEND);
    color_array = glIsEnabled(GL_COLOR_ARRAY);
    glActiveTexture(GL_TEXTURE0);
    glClientActiveTexture(GL_TEXTURE0);
    glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &env0);
    tex2d0 = glIsEnabled(GL_TEXTURE_2D);

    // pass 2: the unit-1 texture with unit-1 coordinates, added
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, bound_tex_unit[1]);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBindBuffer(GL_ARRAY_BUFFER, tc_ptr[1].vbo);
    glTexCoordPointer(tc_ptr[1].size, tc_ptr[1].type, tc_ptr[1].stride, tc_ptr[1].ptr);
    if (color_array)
        glDisableClientState(GL_COLOR_ARRAY);
    glEnable(GL_BLEND);
    if (unit1_env == GL_ADD)
        glBlendFunc(GL_ONE, GL_ONE); // prev + tex1
    else
        glBlendFunc(GL_DST_COLOR, GL_ZERO); // prev * tex1 (GL_MODULATE)
    glDepthMask(GL_FALSE);
    glDepthFunc(GL_LEQUAL);
    // Pass 2 runs with a different vitaGL shader, so on the console its depth doesn't match pass 1 exactly;
    // far away (low depth precision) it only won on scattered pixels: black dots on distant trees /
    // structures. A small depth bias pulls it in front of pass 1. (The game never uses polygon offset.)
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-1.0f, -4.0f);
    draw(arg);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(0.0f, 0.0f);

    // restore the game's state
    glDepthFunc(depth_func);
    glDepthMask(depth_mask);
    glBlendFunc(src, dst);
    if (!blend)
        glDisable(GL_BLEND);
    if (color_array)
        glEnableClientState(GL_COLOR_ARRAY);
    glBindBuffer(GL_ARRAY_BUFFER, tc_ptr[0].vbo);
    glTexCoordPointer(tc_ptr[0].size ? tc_ptr[0].size : 2, tc_ptr[0].type ? tc_ptr[0].type : GL_FLOAT,
                      tc_ptr[0].stride, tc_ptr[0].ptr);
    glBindBuffer(GL_ARRAY_BUFFER, cur_array_buf);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, env0);
    glBindTexture(GL_TEXTURE_2D, bound_tex_unit[0]);
    if (!tex2d0)
        glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0); // vitaGL's unit 1 stays disabled (emulated)
    glClientActiveTexture(GL_TEXTURE0 + cur_client_unit);
}

typedef struct {
    GLenum mode;
    GLint first;
    GLsizei count;
    GLenum type;
    const void *idx;
} draw_args;
static void do_draw_arrays(const void *a) {
    const draw_args *d = a;
    glDrawArrays(d->mode, d->first, d->count);
}
static void do_draw_elements(const void *a) {
    const draw_args *d = a;
    glDrawElements(d->mode, d->count, d->type, d->idx);
}

static void shadows_flush(void);
// ---- UI targets: scissor boxes the game draws with this frame (touch-only menus clip each button to its box), as
// portrait top-left rectangles in game points. uikit.c moves a D-pad focus between them.
#define MAX_UI_TARGETS 48
static float ui_cur[MAX_UI_TARGETS][4], ui_prev[MAX_UI_TARGETS][4];
static int ui_ncur, ui_nprev;
static int scissor_on;
static void ui_target_record(void) {
    if (!scissor_on || bound_fb != screen_fb || ui_ncur >= MAX_UI_TARGETS)
        return;
    float w = game_sc[2], h = game_sc[3];
    // not buttons: thin strips, (nearly) full-width/height bands, big artwork
    if (w < 14 || h < 14 || w >= FB_W - 4 || h >= FB_H - 10 || w * h > FB_W * FB_H / 4)
        return;
    float x = game_sc[0], y = FB_H - game_sc[1] - h; // GL bottom-left -> top-left
    for (int i = 0; i < ui_ncur; i++)
        if (ui_cur[i][0] == x && ui_cur[i][1] == y && ui_cur[i][2] == w && ui_cur[i][3] == h)
            return;
    ui_cur[ui_ncur][0] = x, ui_cur[ui_ncur][1] = y, ui_cur[ui_ncur][2] = w, ui_cur[ui_ncur][3] = h;
    ui_ncur++;
}
static void ui_targets_swap(void) {
    memcpy(ui_prev, ui_cur, sizeof(ui_cur));
    ui_nprev = ui_ncur;
    ui_ncur = 0;
}
int gles_ui_targets(float (*out)[4], int max) {
    int n = ui_nprev < max ? ui_nprev : max;
    memcpy(out, ui_prev, n * sizeof(out[0]));
    return n;
}

static void p_glDrawArrays(GLenum m, GLint first, GLsizei n) {
    shadows_flush();
    ui_target_record();
    TRACE_GL("DrawArrays mode %u first %d n %d", m, first, n);
    st.draws++, st.verts += n;
    int mt = mt_active();
    TIMED(glDrawArrays(m, first, n));
    if (mt) {
        draw_args d = {m, first, n, 0, NULL};
        mt_second_pass(do_draw_arrays, &d);
    }
}
static void p_glDrawElements(GLenum m, GLsizei n, GLenum type, const void *idx) {
    shadows_flush();
    ui_target_record();
    TRACE_GL("DrawElements mode %u n %d type 0x%X idx %p vbo %u ibo %u", m, n, type, idx, cur_array_buf, cur_element_buf);
    if (trace_frame && !cur_array_buf && !cur_element_buf && trace_vptr && n == 4 && type == GL_UNSIGNED_BYTE) {
        const uint8_t *ix = idx;
        const float *v[4];
        for (int k = 0; k < 4; k++)
            v[k] = (const float *)((const uint8_t *)trace_vptr + ix[k] * trace_vstride);
        TRACE_GL("  quad idx %u %u %u %u pos (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f)", ix[0], ix[1], ix[2], ix[3],
                 v[0][0], v[0][1], v[1][0], v[1][1], v[2][0], v[2][1], v[3][0], v[3][1]);
    }
    st.draws++, st.verts += n;
    int mt = mt_active();
    TIMED(glDrawElements(m, n, type, idx));
    if (mt) {
        draw_args d = {m, 0, n, type, idx};
        mt_second_pass(do_draw_elements, &d);
    }
}
// ---- debug: per-texture summary (format, size, average colour) recorded at upload time
typedef struct {
    GLuint id;
    GLenum fmt;
    int w, h, r, g, b;
} dbg_tex;
static dbg_tex dbg_texs[512];
static GLuint dbg_bound_tex[2];
static int dbg_active_unit;
static dbg_tex *dbg_tex_slot(GLuint id) {
    for (int i = 0; i < 512; i++)
        if (dbg_texs[i].id == id || !dbg_texs[i].id) {
            dbg_texs[i].id = id;
            return &dbg_texs[i];
        }
    return &dbg_texs[511];
}
static void dbg_record(GLenum fmt, int w, int h, const uint8_t *px, int bpp, const uint8_t *pal, int pal_n, int pal_bpp) {
    if (!log_debug_mode || !px)
        return;
    dbg_tex *t = dbg_tex_slot(dbg_bound_tex[dbg_active_unit & 1]);
    long r = 0, g = 0, b = 0, n = 0;
    if (pal) { // average of the palette entries
        for (int i = 0; i < pal_n; i++, n++)
            r += pal[i * pal_bpp], g += pal[i * pal_bpp + 1], b += pal[i * pal_bpp + 2];
    } else if (bpp >= 3) {
        for (int i = 0; i < w * h; i += 7, n++)
            r += px[i * bpp], g += px[i * bpp + 1], b += px[i * bpp + 2];
    }
    t->fmt = fmt, t->w = w, t->h = h;
    t->r = n ? r / n : -1, t->g = n ? g / n : -1, t->b = n ? b / n : -1;
}

// GL_UNSIGNED_SHORT_4_4_4_4 / 5_5_5_1 (R in the high bits) -> RGBA8: vitaGL's packed 16-bit RGBA path got the
// channel order wrong (NBA Elite 11's font atlas showed coloured boxes instead of transparency).
// Source rows follow GL_UNPACK_ALIGNMENT (default 4): a 13-pixel 16-bit row is 26 bytes + 2 of padding.
static GLint unpack_alignment = 4;
static int convert16 = 1;
static void g_glPixelStorei(GLenum p, GLint v) {
    if (p == GL_UNPACK_ALIGNMENT && (v == 1 || v == 2 || v == 4 || v == 8))
        unpack_alignment = v;
    glPixelStorei(p, v);
}
static uint8_t *unpack16_rgba(GLenum ty, int w, int h, const void *px) {
    if (!convert16 || !px || (ty != GL_UNSIGNED_SHORT_4_4_4_4 && ty != GL_UNSIGNED_SHORT_5_5_5_1))
        return NULL;
    size_t n = (size_t)w * h, row = ((size_t)w * 2 + unpack_alignment - 1) / unpack_alignment * unpack_alignment;
    uint8_t *o = malloc(n * 4);
    for (size_t i = 0; i < n; i++) {
        unsigned v = *(const uint16_t *)((const uint8_t *)px + (i / w) * row + (i % w) * 2);
        uint8_t *d = o + i * 4;
        if (ty == GL_UNSIGNED_SHORT_4_4_4_4) {
            d[0] = (v >> 12 & 15) * 17, d[1] = (v >> 8 & 15) * 17, d[2] = (v >> 4 & 15) * 17, d[3] = (v & 15) * 17;
        } else {
            d[0] = (v >> 11 & 31) * 255 / 31, d[1] = (v >> 6 & 31) * 255 / 31, d[2] = (v >> 1 & 31) * 255 / 31;
            d[3] = v & 1 ? 255 : 0;
        }
    }
    return o;
}
static void p_glTexImage2D(GLenum t, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty,
                           const void *px) {
    if (l == 0 && ty == GL_UNSIGNED_BYTE)
        dbg_record(f, w, h, px, f == GL_RGBA ? 4 : f == GL_RGB ? 3 : 1, NULL, 0, 0);
    st.tex_uploads++, st.tex_bytes += w * h * 4;
    if (log_debug_mode && l == 0) { // each distinct format once
        static uint32_t seen[32];
        static int nseen;
        uint32_t key = (uint32_t)(ifmt & 0xFFFF) << 16 ^ (f & 0xFFFF) << 4 ^ (ty & 0xFFFF);
        int found = 0;
        for (int i = 0; i < nseen; i++)
            found |= seen[i] == key;
        if (!found && nseen < 32) {
            seen[nseen++] = key;
            l_debug("GL: glTexImage2D ifmt 0x%04X fmt 0x%04X type 0x%04X %dx%d", ifmt, f, ty, w, h);
        }
    }
    if (convert16 && f == GL_RGBA && (ty == GL_UNSIGNED_SHORT_4_4_4_4 || ty == GL_UNSIGNED_SHORT_5_5_5_1)) {
        // always RGBA8, also when allocated empty (NULL) and filled later with glTexSubImage2D (font caches):
        // the sub-image updates are converted too, so storage and updates must agree
        uint8_t *rgba = unpack16_rgba(ty, w, h, px);
        TIMED(glTexImage2D(t, l, GL_RGBA, w, h, b, GL_RGBA, GL_UNSIGNED_BYTE, rgba));
        free(rgba);
        return;
    }
    TIMED(glTexImage2D(t, l, ifmt, w, h, b, f, ty, px));
}
static void p_glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty,
                              const void *px) {
    st.tex_uploads++, st.tex_bytes += w * h * 4;
    uint8_t *rgba = f == GL_RGBA ? unpack16_rgba(ty, w, h, px) : NULL;
    if (rgba) {
        TIMED(glTexSubImage2D(t, l, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba));
        free(rgba);
        return;
    }
    TIMED(glTexSubImage2D(t, l, x, y, w, h, f, ty, px));
}
// OES paletted texture -> RGBA8 (base level). The console's GPU samples palette textures itself and showed
// black dots on alpha-tested objects; Vita3K converts them on the host (no dots). palette=native in
// config.txt keeps vitaGL's native palette upload.
static uint8_t *decode_paletted(GLenum fmt, int w, int h, const uint8_t *src) {
    int p8 = fmt >= 0x8B95, n = p8 ? 256 : 16;
    int bpp = (fmt == 0x8B90 || fmt == 0x8B95) ? 3 : (fmt == 0x8B91 || fmt == 0x8B96) ? 4 : 2;
    uint8_t pal[256][4];
    for (int i = 0; i < n; i++) {
        const uint8_t *e = src + i * bpp;
        if (bpp >= 3) {
            pal[i][0] = e[0], pal[i][1] = e[1], pal[i][2] = e[2], pal[i][3] = bpp == 4 ? e[3] : 255;
        } else {
            unsigned v = e[0] | e[1] << 8; // GLushort, little endian
            if (fmt == 0x8B92 || fmt == 0x8B97) { // R5G6B5
                pal[i][0] = (v >> 11) * 255 / 31, pal[i][1] = ((v >> 5) & 63) * 255 / 63, pal[i][2] = (v & 31) * 255 / 31;
                pal[i][3] = 255;
            } else if (fmt == 0x8B93 || fmt == 0x8B98) { // RGBA4
                pal[i][0] = (v >> 12) * 17, pal[i][1] = ((v >> 8) & 15) * 17, pal[i][2] = ((v >> 4) & 15) * 17;
                pal[i][3] = (v & 15) * 17;
            } else { // RGB5_A1
                pal[i][0] = (v >> 11) * 255 / 31, pal[i][1] = ((v >> 6) & 31) * 255 / 31;
                pal[i][2] = ((v >> 1) & 31) * 255 / 31, pal[i][3] = (v & 1) ? 255 : 0;
            }
        }
    }
    const uint8_t *idx = src + n * bpp;
    uint8_t *out = malloc((size_t)w * h * 4);
    if (!out)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        int k = p8 ? idx[i] : ((i & 1) ? (idx[i >> 1] & 15) : (idx[i >> 1] >> 4)); // first texel = high nibble
        memcpy(out + i * 4, pal[k], 4);
    }
    return out;
}

static void p_glCompressedTexImage2D(GLenum t, GLint l, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz,
                                     const void *data) {
    st.tex_uploads++, st.compressed++, st.tex_bytes += sz;
    if (log_debug_mode && l == 0 && fmt >= 0x8B90 && fmt <= 0x8B99) {
        static int n;
        if (n++ < 400 && w == 256)
            l_debug("GL: paletted upload tex %u fmt 0x%X %dx%d", dbg_bound_tex[dbg_active_unit & 1], fmt, w, h);
    }
    if (l == 0 && fmt >= 0x8B90 && fmt <= 0x8B99) { // OES paletted: palette first
        int p8 = fmt >= 0x8B95, pal_bpp = (fmt == 0x8B90 || fmt == 0x8B95) ? 3 : (fmt == 0x8B91 || fmt == 0x8B96) ? 4 : 2;
        if (pal_bpp >= 3)
            dbg_record(fmt, w, h, data, 0, data, p8 ? 256 : 16, pal_bpp);
        else
            dbg_record(fmt, w, h, data, 0, NULL, 0, 0);
    }
    static int logged;
    if (logged++ < 8)
        l_debug("GL: compressed texture fmt 0x%04X %dx%d (%d bytes)", fmt, w, h, sz);
    if (!palette_native && fmt >= 0x8B90 && fmt <= 0x8B99 && l <= 0 && t == GL_TEXTURE_2D && data && w > 0 && h > 0) {
        // level <= 0: -level extra mip levels may follow; only the base level is converted
        uint8_t *rgba = decode_paletted(fmt, w, h, data);
        if (rgba) {
            TIMED(glTexImage2D(t, 0, GL_RGBA, w, h, b, GL_RGBA, GL_UNSIGNED_BYTE, rgba));
            free(rgba);
            return;
        }
    }
    TIMED(glCompressedTexImage2D(t, l, fmt, w, h, b, sz, data));
}

typedef struct {
    GLuint id;
    GLsizei w, h;
    GLenum fmt;
} rb_info;
static rb_info rbs[32];

static rb_info *rb_get(GLuint id) {
    for (int i = 0; i < 32; i++)
        if (rbs[i].id == id)
            return &rbs[i];
    for (int i = 0; i < 32; i++)
        if (!rbs[i].id) {
            rbs[i].id = id;
            return &rbs[i];
        }
    return &rbs[31];
}

// ---------------------------------------------------------------- OES framebuffer objects

static void g_glGenFramebuffersOES(GLsizei n, GLuint *ids) { glGenFramebuffers(n, ids); }
static void fb_color_set(GLuint fb, GLuint rb);
static void g_glDeleteFramebuffersOES(GLsizei n, const GLuint *ids) {
    for (int i = 0; i < n; i++) {
        if (ids[i] == screen_fb)
            screen_fb = 0;
        fb_color_set(ids[i], 0);
    }
    glDeleteFramebuffers(n, (GLuint *)ids);
}
static void g_glBindFramebufferOES(GLenum target, GLuint fb) {
    TRACE_GL("BindFramebuffer %u", fb);

    bound_fb = fb;
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
}
static void g_glGenRenderbuffersOES(GLsizei n, GLuint *ids) { glGenRenderbuffers(n, ids); }
static void g_glDeleteRenderbuffersOES(GLsizei n, const GLuint *ids) {
    for (int i = 0; i < n; i++) {
        rb_get(ids[i])->id = 0;
        if (ids[i] == drawable_rb)
            drawable_rb = 0;
    }
    glDeleteRenderbuffers(n, (GLuint *)ids);
}
static void g_glBindRenderbufferOES(GLenum target, GLuint rb) {
    bound_rb = rb;
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
}
static void g_glRenderbufferStorageOES(GLenum target, GLenum fmt, GLsizei w, GLsizei h) {
    rb_info *r = rb_get(bound_rb);
    r->w = w, r->h = h, r->fmt = fmt;
    if (fmt == GL_DEPTH_COMPONENT24_OES)
        fmt = GL_DEPTH_COMPONENT16_OES;
    if (w == FB_W && h == FB_H) // depth buffer of the screen framebuffer: match the scaled color texture
        w = TEX_W, h = TEX_H;
    glRenderbufferStorage(GL_RENDERBUFFER, fmt, w, h);
    l_info("GL: renderbuffer %u storage 0x%04X %dx%d", bound_rb, fmt, w, h);
}
// No MSAA on our side: a multisampled renderbuffer is just a regular one.
static void g_glRenderbufferStorageMultisampleAPPLE(GLenum target, GLsizei samples, GLenum fmt, GLsizei w, GLsizei h) {
    g_glRenderbufferStorageOES(target, fmt, w, h);
}
static void detect_emulator(void);
// Color renderbuffer attached to each framebuffer: some games (NBA JAM) attach the color renderbuffer BEFORE
// -[EAGLContext renderbufferStorage:fromDrawable:], so the screen is recognised when either call comes second.
static struct {
    GLuint fb, rb;
} fb_color[16];
static void fb_color_set(GLuint fb, GLuint rb) {
    int free_i = -1;
    for (int i = 0; i < 16; i++) {
        if (fb_color[i].fb == fb) {
            fb_color[i].rb = rb;
            return;
        }
        if (!fb_color[i].fb && free_i < 0)
            free_i = i;
    }
    if (free_i >= 0)
        fb_color[free_i].fb = fb, fb_color[free_i].rb = rb;
}
static void attach_screen(GLuint fb) { // fb must be bound
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, screen_tex, 0);
    screen_fb = fb;
    l_info("GL: framebuffer %u is the screen", screen_fb);
    detect_emulator();
}
static void g_glFramebufferRenderbufferOES(GLenum target, GLenum attach, GLenum rbtarget, GLuint rb) {
    if (attach == GL_COLOR_ATTACHMENT0_OES)
        fb_color_set(bound_fb, rb);
    if (attach == GL_COLOR_ATTACHMENT0_OES && rb && rb == drawable_rb) {
        attach_screen(bound_fb);
        return;
    }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, attach, GL_RENDERBUFFER, rb);
}
static void g_glFramebufferTexture2DOES(GLenum target, GLenum attach, GLenum textarget, GLuint tex, GLint level) {
    l_info("GL: texture %u is a render target (fb %u)", tex, bound_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, attach, textarget, tex, level);
}
static GLenum g_glCheckFramebufferStatusOES(GLenum target) { return GL_FRAMEBUFFER_COMPLETE_OES; }
static void g_glGetRenderbufferParameterivOES(GLenum target, GLenum pname, GLint *v) {
    rb_info *r = rb_get(bound_rb);
    if (pname == GL_RENDERBUFFER_WIDTH_OES)
        *v = r->w;
    else if (pname == GL_RENDERBUFFER_HEIGHT_OES)
        *v = r->h;
    else if (pname == GL_RENDERBUFFER_INTERNAL_FORMAT_OES)
        *v = r->fmt;
    else
        *v = 0;
}
static void g_glDiscardFramebufferEXT(GLenum target, GLsizei n, const GLenum *att) {}
static void g_glResolveMultisampleFramebufferAPPLE(void) {}

void gles_drawable_storage(void) {
    drawable_rb = bound_rb;
    rb_info *r = rb_get(bound_rb);
    r->w = FB_W, r->h = FB_H, r->fmt = GL_RGBA;
    l_info("GL: renderbuffer %u backs the CAEAGLLayer (%dx%d)", drawable_rb, FB_W, FB_H);
    for (int i = 0; i < 16; i++) // already attached to a framebuffer: that one is the screen
        if (fb_color[i].fb && fb_color[i].rb == drawable_rb && fb_color[i].fb != screen_fb) {
            GLuint prev = bound_fb;
            glBindFramebuffer(GL_FRAMEBUFFER, fb_color[i].fb);
            attach_screen(fb_color[i].fb);
            glBindFramebuffer(GL_FRAMEBUFFER, prev);
        }
}

static void g_glGetIntegerv(GLenum pname, GLint *v) {
    if (pname == GL_MAX_SAMPLES_APPLE) {
        *v = 1;
        return;
    }
    if (pname == GL_FRAMEBUFFER_BINDING) {
        *v = bound_fb;
        return;
    }
    if (pname == GL_VIEWPORT || pname == GL_SCISSOR_BOX) {
        memcpy(v, pname == GL_VIEWPORT ? game_vp : game_sc, 4 * sizeof(GLint));
        return;
    }
    glGetIntegerv(pname, v);
}

static void g_glGetFloatv(GLenum pname, GLfloat *v) {
    if (pname == GL_VIEWPORT || pname == GL_SCISSOR_BOX) {
        GLint i[4];
        g_glGetIntegerv(pname, i);
        for (int k = 0; k < 4; k++)
            v[k] = (GLfloat)i[k];
        return;
    }
    glGetFloatv(pname, v);
}

// ---------------------------------------------------------------- softfp entry points

SOFTFP static void g_glClearColor(float r, float g, float b, float a) { glClearColor(r, g, b, a); }
SOFTFP static void g_glColor4f(float r, float g, float b, float a) { glColor4f(r, g, b, a); }
SOFTFP static void g_glDepthRangef(float n, float f) { glDepthRangef(n, f); }
SOFTFP static void g_glTexEnvf(GLenum t, GLenum p, float v) {
    if (t == GL_TEXTURE_ENV && p == GL_TEXTURE_ENV_MODE && env_active_unit() == 1)
        unit1_env = (int)v;
    if (env_active_unit() == 1)
        return;
    glTexEnvf(t, p, v);
}
SOFTFP static void g_glTexParameterf(GLenum t, GLenum p, float v) { glTexParameteri(t, p, (GLint)v); }
// debug: log every matrix operation of one frame (frame 900) to diagnose degenerate transforms
static GLint trace_mode = GL_MODELVIEW;
static void t_glMatrixMode(GLenum m) {
    trace_mode = m;
    TRACE_GL("MatrixMode 0x%04X", m);
    glMatrixMode(m);
}
static void t_glLoadIdentity(void) {
    TRACE_GL("LoadIdentity");
    glLoadIdentity();
}
static void t_glLoadMatrixf(const float *m) {
    TRACE_GL("LoadMatrixf [%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f]", m[0], m[1],
             m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    glLoadMatrixf(m);
}
static void t_glMultMatrixf(const float *m) {
    TRACE_GL("MultMatrixf [%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f]", m[0], m[1],
             m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    glMultMatrixf(m);
}
static void t_glPushMatrix(void) {
    TRACE_GL("PushMatrix");
    glPushMatrix();
}
static void t_glPopMatrix(void) {
    TRACE_GL("PopMatrix");
    glPopMatrix();
}
SOFTFP static void g_glTranslatef(float x, float y, float z) {
    TRACE_GL("Translatef %.3f %.3f %.3f", x, y, z);
    glTranslatef(x, y, z);
}
// OES_mapbuffer, emulated with a persistent CPU shadow per buffer. Games map / write / draw the same VBO many
// times (NBA Elite 11 maps one 650 KB mesh buffer once per sub-mesh while loading): mapping returns the shadow,
// unmapping only marks it dirty, and dirty buffers are uploaded once, right before the next draw. The shadow
// follows the game's glBufferData / glBufferSubData so it never goes stale.
typedef struct {
    GLuint buf;
    GLint size;
    uint8_t *copy;
    int dirty;
    GLenum target;
} shadow_buf;
#define MAX_SHADOWS 64
#define SHADOW_GUARD 256
static shadow_buf shadows[MAX_SHADOWS];
static int any_dirty;
static shadow_buf *shadow_find(GLuint buf, int create) {
    if (!buf)
        return NULL;
    for (int i = 0; i < MAX_SHADOWS; i++)
        if (shadows[i].buf == buf)
            return &shadows[i];
    if (!create)
        return NULL;
    for (int i = 0; i < MAX_SHADOWS; i++)
        if (!shadows[i].buf) {
            shadows[i].buf = buf;
            return &shadows[i];
        }
    return NULL;
}
// Buffer bindings of secondary threads (a loader thread maps and fills its own VBOs; the main thread's are
// cur_array_buf / cur_element_buf).
static struct {
    SceUID tid;
    GLuint array, element;
} bg_buf[16];
static GLuint *bg_buf_slot(GLenum target) {
    SceUID me = sceKernelGetThreadId();
    int f = -1;
    for (int i = 0; i < 16; i++) {
        if (bg_buf[i].tid == me)
            return target == GL_ELEMENT_ARRAY_BUFFER ? &bg_buf[i].element : &bg_buf[i].array;
        if (!bg_buf[i].tid && f < 0)
            f = i;
    }
    if (f < 0)
        f = 15;
    bg_buf[f].tid = me, bg_buf[f].array = bg_buf[f].element = 0;
    return target == GL_ELEMENT_ARRAY_BUFFER ? &bg_buf[f].element : &bg_buf[f].array;
}
static int gl_is_bg(void);
static GLuint bound_buffer(GLenum target) {
    if (gl_is_bg())
        return *bg_buf_slot(target);
    return target == GL_ELEMENT_ARRAY_BUFFER ? cur_element_buf : cur_array_buf;
}
// keep an existing shadow in sync with the game's own uploads
static void shadow_on_buffer_data(GLenum target, GLsizeiptr size, const void *data) {
    shadow_buf *sb = shadow_find(bound_buffer(target), 0);
    if (!sb)
        return;
    if (sb->size < size)
        sb->copy = realloc(sb->copy, size + SHADOW_GUARD);
    sb->size = size;
    memset(sb->copy + size, 0xA5, SHADOW_GUARD);
    if (data)
        memcpy(sb->copy, data, size);
    sb->dirty = 0;
}
static void shadow_on_buffer_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
    shadow_buf *sb = shadow_find(bound_buffer(target), 0);
    if (sb && data && off >= 0 && off + size <= sb->size)
        memcpy(sb->copy + off, data, size);
}
static void *g_glMapBufferOES(GLenum target, GLenum access) {
    GLuint buf = bound_buffer(target);
    GLint size = 0;
    glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
    if (!buf || size <= 0)
        return NULL;
    shadow_buf *sb = shadow_find(buf, 0);
    if (!sb || sb->size != size) {
        if (!sb)
            sb = shadow_find(buf, 1);
        if (!sb)
            return NULL;
        sb->copy = realloc(sb->copy, size + SHADOW_GUARD);
        memset(sb->copy + size, 0xA5, SHADOW_GUARD);
        sb->size = size;
        void *gpu = glMapBuffer(target, GL_READ_ONLY); // initial contents, once
        if (gpu) {
            memcpy(sb->copy, gpu, size);
            glUnmapBuffer(target);
        }
    }
    sb->target = target;
    {
        static int n;
        if (n++ < 40)
            l_debug("GL: map buffer %u size %d (%s)", buf, size, gl_is_bg() ? "loader" : "main");
    }
    return sb->copy;
}
static GLboolean g_glUnmapBufferOES(GLenum target) {
    shadow_buf *sb = shadow_find(bound_buffer(target), 0);
    if (!sb)
        return GL_FALSE;
    { // safety check: writes past the mapped size (guard bytes after every shadow)
        int over = -1;
        for (int k = SHADOW_GUARD - 1; k >= 0; k--)
            if (sb->copy[sb->size + k] != 0xA5) {
                over = k + 1;
                break;
            }
        if (over > 0) {
            static int n;
            GLint real = 0;
            glGetBufferParameteriv(target, GL_BUFFER_SIZE, &real);
            if (n++ < 10)
                l_error("GL: mapped buffer overflow: buffer %u size %d (GL says %d), written %d+ bytes past, %s thread", sb->buf,
                        sb->size, real, over, gl_is_bg() ? "loader" : "main");
            memset(sb->copy + sb->size, 0xA5, SHADOW_GUARD);
        }
    }
    sb->dirty = 1;
    sb->target = target;
    any_dirty = 1;
    return GL_TRUE;
}
static void d_glDeleteBuffers(GLsizei n, const GLuint *ids) {
    for (GLsizei k = 0; ids && k < n; k++) {
        shadow_buf *sb = shadow_find(ids[k], 0);
        if (sb) {
            free(sb->copy);
            memset(sb, 0, sizeof(*sb));
        }
    }
    glDeleteBuffers(n, ids);
}
static void shadows_flush(void) {
    if (!any_dirty)
        return;
    any_dirty = 0;
    for (int i = 0; i < MAX_SHADOWS; i++)
        if (shadows[i].buf && shadows[i].dirty) {
            shadow_buf *sb = &shadows[i];
            glBindBuffer(sb->target, sb->buf);
            glBufferData(sb->target, sb->size, sb->copy, GL_DYNAMIC_DRAW);
            sb->dirty = 0;
        }
    glBindBuffer(GL_ARRAY_BUFFER, bound_buffer(GL_ARRAY_BUFFER));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, bound_buffer(GL_ELEMENT_ARRAY_BUFFER));
}

// glGetError: iOS drivers raised no errors where vitaGL may (calls it emulates differently); games treat any error
// as fatal (e.g. the PowerVR SDK texture loader deletes the texture). Errors are logged, the game sees none.
static GLenum g_glGetError(void) {
    GLenum e = glGetError();
    if (e) {
        static int n;
        if (n++ < 20)
            l_debug("GL: error 0x%04X hidden from the game", e);
    }
    return GL_NO_ERROR;
}
SOFTFP static void g_glRotatef(float a, float x, float y, float z) {
    TRACE_GL("Rotatef %.3f %.3f %.3f %.3f", a, x, y, z);
    glRotatef(a, x, y, z);
}
SOFTFP static void g_glScalef(float x, float y, float z) {
    TRACE_GL("Scalef %.3f %.3f %.3f", x, y, z);
    glScalef(x, y, z);
}
SOFTFP static void g_glOrthof(float l, float r, float b, float t, float n, float f) {
    TRACE_GL("Orthof %.3f %.3f %.3f %.3f %.3f %.3f", l, r, b, t, n, f);
    glOrthof(l, r, b, t, n, f);
}
SOFTFP static void g_glFogf(GLenum p, float v) { glFogf(p, v); }
SOFTFP static void g_glPolygonOffset(float f, float u) { glPolygonOffset(f, u); }
SOFTFP static void g_glMaterialf(GLenum face, GLenum p, float v) { glMaterialf(face, p, v); }
SOFTFP static void g_glLightf(GLenum l, GLenum p, float v) { glLightfv(l, p, &v); }
SOFTFP static void g_glLightModelf(GLenum p, float v) { glLightModelfv(p, &v); }
// OES_matrix_palette (hardware skinning) is not available: the game falls back to its CPU skinning engine.
static void g_gl_unsupported_palette(void) {
    static int once;
    if (!once++)
        l_warn("GL: OES_matrix_palette call ignored");
}
static void g_glCompressedTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                        GLenum fmt, GLsizei size, const void *data) {
    static int once;
    if (!once++)
        l_warn("GL: glCompressedTexSubImage2D(fmt 0x%04X) ignored", fmt);
}
SOFTFP static void g_glAlphaFunc(GLenum f, float ref) { glAlphaFunc(f, ref); }
static void g_glBlendEquationOES(GLenum mode) { glBlendEquation(mode); }

// ---------------------------------------------------------------- init / present

static void gl_threads_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_NORMAL);
    pthread_mutex_init(&gl_mtx, &a);
    pthread_mutexattr_destroy(&a);
    gl_main_tid = sceKernelGetThreadId();
}
static void gl_lock(void);
static void gles_handoff(void);
void gles_init(void) {
    gl_threads_init();
    gl_lock(); // the main thread holds the GL token, except while it blocks (gles_yield_begin)
    gles_load_config();
    cpu_init(core3_want);
    // vitaGL's garbage collector (frees textures / buffers every few frames) ran on any core, the main thread's too
    vglSetupGarbageCollector(0x10000100, cpu_light_mask());
    // Triple buffering: a frame that misses a vblank doesn't block the game until the next one
    // (the game paces itself at 30 fps with its own timer).
    vglUseTripleBuffering(GL_TRUE);
    vglInitExtended(0, SCR_W, SCR_H, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    glGenTextures(1, &screen_tex);
    glBindTexture(GL_TEXTURE_2D, screen_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_W, TEX_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);
    l_info("vitaGL: screen texture %ux%u (game sees %ux%u) -> %ux%u at x=%d", TEX_W, TEX_H, FB_W, FB_H, DST_W, DST_H,
           DST_X);
}

extern int ime_active(void);
extern int uikit_orientation(void);

// Debug: log distinct viewport / scissor rectangles (first 32 of each).
static void log_rect(const char *what, int *seen, int x, int y, int w, int h) {
    if (!log_debug_mode)
        return;
    int key = (x & 0x3FF) | (y & 0x3FF) << 10 | ((w + h) & 0xFFF) << 20;
    for (int i = 0; i < 32; i++) {
        if (seen[i] == key)
            return;
        if (!seen[i]) {
            seen[i] = key;
            l_debug("GL: %s(%d, %d, %d, %d) fb=%u", what, x, y, w, h, bound_fb);
            return;
        }
    }
}
static inline GLint rs(GLint v) { return (GLint)(v * RS + (v >= 0 ? 0.5f : -0.5f)); }
// the game's own viewport / scissor box (unscaled), returned by glGetIntegerv: games save and restore them around
// render-to-texture passes, and vitaGL's values are the scaled (render scale RS) ones
static void g_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    game_vp[0] = x, game_vp[1] = y, game_vp[2] = w, game_vp[3] = h;
    TRACE_GL("Viewport %d %d %d %d", x, y, w, h);
    static int seen[32];
    log_rect("glViewport", seen, x, y, w, h);
    if (bound_fb && bound_fb == screen_fb)
        glViewport(rs(x), rs(y), rs(w), rs(h));
    else
        glViewport(x, y, w, h);
}
// glCopyTex(Sub)Image2D from the screen framebuffer, which is rendered RS times larger than the game believes:
// read the scaled region, box-filter it down to the requested size, upload (iOS games compose textures this way,
// e.g. NBA Elite 11 builds its player jerseys / faces on screen during loading).
static void copy_from_screen(GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) {
    if (w <= 0 || h <= 0)
        return;
    int sx = rs(x), sy = rs(y), sw = rs(x + w) - sx, sh = rs(y + h) - sy;
    uint8_t *src = malloc((size_t)sw * sh * 4), *dst = malloc((size_t)w * h * 4);
    // vitaGL stores framebuffer objects bottom row first (it flips the viewport), but its glReadPixels reads them as
    // top row first: on the console the jerseys were drawn correctly and read from the wrong (empty) half -> black.
    // Read the screen texture memory directly instead (a 1-pixel glReadPixels first makes vitaGL flush the scene).
    {
        uint8_t px1[4];
        glReadPixels(sx, sy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px1);
        GLint prev = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
        glBindTexture(GL_TEXTURE_2D, screen_tex);
        const uint8_t *mem = vglGetTexDataPointer(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, prev);
        const int stride = ((TEX_W + 7) & ~7) * 4;
        if (mem && sx >= 0 && sy >= 0 && sx + sw <= TEX_W && sy + sh <= TEX_H) {
            for (int j = 0; j < sh; j++) // GL row sy + j (bottom-up) = memory row sy + j
                memcpy(src + (size_t)j * sw * 4, mem + (size_t)(sy + j) * stride + (size_t)sx * 4, (size_t)sw * 4);
        } else
            glReadPixels(sx, sy, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, src);
    }
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int x0 = i * sw / w, x1 = (i + 1) * sw / w, y0 = j * sh / h, y1 = (j + 1) * sh / h;
            if (x1 <= x0)
                x1 = x0 + 1;
            if (y1 <= y0)
                y1 = y0 + 1;
            unsigned acc[4] = {0}, n = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++, n++)
                    for (int c = 0; c < 4; c++)
                        acc[c] += src[((size_t)yy * sw + xx) * 4 + c];
            for (int c = 0; c < 4; c++)
                dst[((size_t)j * w + i) * 4 + c] = acc[c] / n;
        }
    glTexSubImage2D(target, level, xo, yo, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    free(src);
    free(dst);
}
static void g_glCopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) {
    if (!first_copy_frame)
        first_copy_frame = frames_now;
    if (!ring_dump && trace_frame == 2)
        ring_dump = 1;
    TRACE_GL("CopyTexSubImage2D lvl %d dst %d,%d src %d,%d %dx%d", level, xo, yo, x, y, w, h);
    {
        static int n;
        if (n++ < 20)
        {
            GLint bt = 0, au = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bt);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &au);
            l_debug("GL: CopyTexSubImage2D lvl %d dst %d,%d src %d,%d %dx%d fb %u (screen %u) tex %d (screen_tex %u) unit 0x%X",
                    level, xo, yo, x, y, w, h, bound_fb, screen_fb, bt, screen_tex, au);
        }
    }
    if (bound_fb && bound_fb == screen_fb && RS != 1.0f)
        copy_from_screen(target, level, xo, yo, x, y, w, h);
    else
        glCopyTexSubImage2D(target, level, xo, yo, x, y, w, h);
}
static void g_glCopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) {
    {
        static int n;
        if (n++ < 20)
            l_debug("GL: CopyTexImage2D lvl %d fmt 0x%X src %d,%d %dx%d fb %u (screen %u)", level, ifmt, x, y, w, h, bound_fb,
                    screen_fb);
    }
    if (bound_fb && bound_fb == screen_fb && RS != 1.0f) {
        glTexImage2D(target, level, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        copy_from_screen(target, level, 0, 0, x, y, w, h);
    } else
        glCopyTexImage2D(target, level, ifmt, x, y, w, h, b);
}
// Texture names the game generated. Defensive: a game deleting names it never got from glGenTextures (stale
// handles, "delete 1..n" clean-ups) would destroy the loader's own textures (the screen), so only the game's own
// names are deleted (a warning is logged otherwise).
#define MAX_TEX_NAMES 65536
static uint8_t game_tex[MAX_TEX_NAMES / 8];
static void d_glGenTextures(GLsizei n, GLuint *ids) {
    glGenTextures(n, ids);
    for (GLsizei i = 0; ids && i < n; i++)
        if (ids[i] < MAX_TEX_NAMES)
            game_tex[ids[i] >> 3] |= 1 << (ids[i] & 7);
}
static void d_glDeleteTextures(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; ids && i < n; i++) {
        GLuint t = ids[i];
        if (!t)
            continue;
        if (t < MAX_TEX_NAMES && !(game_tex[t >> 3] & (1 << (t & 7)))) {
            static int warned;
            if (warned++ < 20)
                l_warn("GL: game deleted texture %u it does not own (screen %u): ignored", t, screen_tex);
            continue;
        }
        if (t < MAX_TEX_NAMES)
            game_tex[t >> 3] &= ~(1 << (t & 7));
        glDeleteTextures(1, &t);
    }
}
static GLboolean d_glIsTexture(GLuint t) { return t && t < MAX_TEX_NAMES && (game_tex[t >> 3] & (1 << (t & 7))); }
static void t_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    TRACE_GL("ColorMask %d %d %d %d", r, g, b, a);
    // GLboolean is "nonzero = true"; some games pass other values (NBA Elite 11: 1,2,4,8). vitaGL tests them as
    // booleans already; normalised anyway for the trace and for any 0/1 assumption.
    glColorMask(r != 0, g != 0, b != 0, a != 0);
}
static void t_glDepthMask(GLboolean m) {
    TRACE_GL("DepthMask %d", m);
    glDepthMask(m != 0);
}
static void t_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void *d) {
    TRACE_GL("ReadPixels %d %d %d %d", x, y, w, h);
    glReadPixels(x, y, w, h, f, t, d);
}
static void t_glFinish(void) {
    TRACE_GL("Finish");
    glFinish();
}
static void t_glFlush(void) {
    TRACE_GL("Flush");
    glFlush();
}
static void t_glTexParameteri(GLenum t, GLenum p, GLint v) {
    TRACE_GL("TexParameteri 0x%X 0x%X", p, v);
    glTexParameteri(t, p, v);
}
static void t_glStencilFunc(GLenum f, GLint r, GLuint m) {
    TRACE_GL("StencilFunc 0x%X %d 0x%X", f, r, m);
    glStencilFunc(f, r, m);
}
static void t_glClear(GLbitfield m) {
    TRACE_GL("Clear 0x%X", m);
    glClear(m);
}
// Vita3K keeps render targets on the host GPU: what is drawn into the screen texture never reaches guest memory,
// while on the console it does. Probe it once (clear to magenta, read the texture memory): on Vita3K the scissor
// box of a framebuffer object comes out mirrored vertically (menus cut off), on the console it is right.
static int on_emulator;
static void detect_emulator(void) {
    GLfloat cc[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(1, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, screen_tex);
    const uint8_t *px = vglGetTexDataPointer(GL_TEXTURE_2D);
    on_emulator = !(px && px[0] == 0xFF && px[1] == 0 && px[2] == 0xFF);
    glBindTexture(GL_TEXTURE_2D, prev);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    if (sc)
        glEnable(GL_SCISSOR_TEST);
    l_info("GL: running on %s (probe %02X %02X %02X)", on_emulator ? "Vita3K" : "the console", px ? px[0] : 0,
           px ? px[1] : 0, px ? px[2] : 0);
}
static void g_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    game_sc[0] = x, game_sc[1] = y, game_sc[2] = w, game_sc[3] = h;
    TRACE_GL("Scissor %d %d %d %d", x, y, w, h);
    static int seen[32];
    log_rect("glScissor", seen, x, y, w, h);
    // On Vita3K the scissor box of a framebuffer object comes out mirrored vertically (NBA Elite 11's menus were cut
    // off at the box edge): pre-mirror it there only. The console is right as is (mirroring hid buttons and text).
    if (bound_fb && bound_fb == screen_fb && on_emulator)
        glScissor(rs(x), rs(FB_H - y - h), rs(w), rs(h));
    else if (bound_fb && bound_fb == screen_fb)
        glScissor(rs(x), rs(y), rs(w), rs(h));
    else
        glScissor(x, y, w, h);
}

// ---- loader-drawn menu (uikit.c) over the game image
extern int uikit_menu(const char ***labels, int *n, int *sel);
extern int text_render_rgba(const char *s, int size, uint8_t **out, int *w, int *h);
static struct {
    const char *str; // label pointer (NSString storage, stable while the alert lives)
    char copy[64];
    GLuint tex;
    int w, h;
} label_cache[16];

static int label_texture(const char *s, int *w, int *h) {
    int free_slot = -1;
    for (int i = 0; i < 16; i++) {
        if (label_cache[i].tex && !strncmp(label_cache[i].copy, s, sizeof(label_cache[i].copy) - 1)) {
            *w = label_cache[i].w, *h = label_cache[i].h;
            return label_cache[i].tex;
        }
        if (!label_cache[i].tex && free_slot < 0)
            free_slot = i;
    }
    if (free_slot < 0) { // full: recycle slot 0
        glDeleteTextures(1, &label_cache[0].tex);
        label_cache[0].tex = 0;
        free_slot = 0;
    }
    uint8_t *px;
    if (!text_render_rgba(s, 30, &px, w, h))
        return 0;
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, *w, *h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(px);
    label_cache[free_slot].tex = t, label_cache[free_slot].w = *w, label_cache[free_slot].h = *h;
    snprintf(label_cache[free_slot].copy, sizeof(label_cache[free_slot].copy), "%s", s);
    return t;
}

static void fill_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    const float v[] = {x, y, x + w, y, x, y + h, x + w, y + h};
    glDisable(GL_TEXTURE_2D);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glColor4f(r, g, b, a);
    glVertexPointer(2, GL_FLOAT, 0, v);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void draw_menu(void) {
    const char **labels;
    int n, sel;
    if (!uikit_menu(&labels, &n, &sel))
        return;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    fill_rect(0, 0, SCR_W, SCR_H, 0, 0, 0, 0.55f); // dim the paused game
    const float bw = 440, bh = 62, gap = 14, total = n * bh + (n - 1) * gap;
    float x = (SCR_W - bw) / 2, y = (SCR_H - total) / 2;
    for (int i = 0; i < n; i++, y += bh + gap) {
        if (i == sel) {
            fill_rect(x - 4, y - 4, bw + 8, bh + 8, 1.0f, 0.55f, 0.1f, 0.95f); // orange frame
            fill_rect(x, y, bw, bh, 0.16f, 0.1f, 0.05f, 0.95f);
        } else
            fill_rect(x, y, bw, bh, 0.08f, 0.08f, 0.1f, 0.85f);
        int tw, th;
        GLuint t = label_texture(labels[i] ? labels[i] : "", &tw, &th);
        if (!t)
            continue;
        float tx = x + (bw - tw) / 2, ty = y + (bh - th) / 2;
        const float v[] = {tx, ty, tx + tw, ty, tx, ty + th, tx + tw, ty + th};
        static const float uv[] = {0, 0, 1, 0, 0, 1, 1, 1};
        glEnable(GL_TEXTURE_2D);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glColor4f(1, 1, 1, 1);
        glVertexPointer(2, GL_FLOAT, 0, v);
        glTexCoordPointer(2, GL_FLOAT, 0, uv);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glDisable(GL_BLEND);
    glColor4f(1, 1, 1, 1);
}

// Re-present the last frame when the game hasn't presented for ~1/30 s (keeps system dialogs running).
void gles_present(void);
void gles_keepalive(void) {
    if (now_us() - last_present > 33000)
        gles_present();
}

static void gles_present_impl(void) {
    static const GLenum caps[] = {GL_BLEND, GL_ALPHA_TEST, GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_CULL_FACE,
                                  GL_FOG, GL_LIGHTING, GL_TEXTURE_2D};
    enum { NCAPS = sizeof(caps) / sizeof(caps[0]) };
    GLboolean on[NCAPS], tca, va, ca, na;
    GLint tex, mode, active, vp[4];
    for (int i = 0; i < NCAPS; i++)
        on[i] = glIsEnabled(caps[i]);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    GLint client_active = GL_TEXTURE0;
    glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE, &client_active);
    // texture unit 1 must not take part in the loader's quad (a game leaving it enabled would texture the screen)
    glActiveTexture(GL_TEXTURE1);
    glClientActiveTexture(GL_TEXTURE1);
    GLboolean u1_tex = glIsEnabled(GL_TEXTURE_2D), u1_tca = glIsEnabled(GL_TEXTURE_COORD_ARRAY);
    glDisable(GL_TEXTURE_2D);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glActiveTexture(GL_TEXTURE0);
    glClientActiveTexture(GL_TEXTURE0);
    tca = glIsEnabled(GL_TEXTURE_COORD_ARRAY);
    va = glIsEnabled(GL_VERTEX_ARRAY);
    ca = glIsEnabled(GL_COLOR_ARRAY);
    na = glIsEnabled(GL_NORMAL_ARRAY);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glGetIntegerv(GL_VIEWPORT, vp);
    GLint array_buf = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buf);
    GLint blend_src = GL_ONE, blend_dst = GL_ZERO;
    glGetIntegerv(GL_BLEND_SRC, &blend_src);
    glGetIntegerv(GL_BLEND_DST, &blend_dst);
    GLfloat color[4] = {1, 1, 1, 1};
    glGetFloatv(GL_CURRENT_COLOR, color);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SCR_W, SCR_H);
    for (int i = 0; i < NCAPS; i++)
        glDisable(caps[i]);
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glBindTexture(GL_TEXTURE_2D, screen_tex);
    {
        static void *first_ptr;
        void *ptr = vglGetTexDataPointer(GL_TEXTURE_2D);
        if (!first_ptr) {
            first_ptr = ptr;
        }
        else if (ptr != first_ptr) {
            l_warn("GL: screen texture storage moved %p -> %p at frame %d", first_ptr, ptr, frames);
            first_ptr = ptr;
        }
    }
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glMatrixMode(GL_TEXTURE);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrthof(0, SCR_W, SCR_H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    // Screen corners TL, TR, BL, BR -> portrait texture coordinates (see uikit.c map_touch()).
    static const float uv_right[] = {1, 1, 1, 0, 0, 1, 0, 0}; // UIInterfaceOrientationLandscapeRight
    static const float uv_left[] = {0, 0, 0, 1, 1, 0, 1, 1};  // UIInterfaceOrientationLandscapeLeft
    const float xy[] = {DST_X, 0, DST_X + DST_W, 0, DST_X, SCR_H, DST_X + DST_W, SCR_H};
    glVertexPointer(2, GL_FLOAT, 0, xy);
#ifdef GAME_LANDSCAPE_UI
    static const float uv_upright[] = {0, 1, 1, 1, 0, 0, 1, 0}; // landscape drawable, GL rows bottom-up
    (void)uv_left, (void)uv_right;
    glTexCoordPointer(2, GL_FLOAT, 0, uv_upright);
#else
    glTexCoordPointer(2, GL_FLOAT, 0, uikit_orientation() == 4 ? uv_left : uv_right);
#endif
    // a movie playing (movie.c) replaces the game image; its frames are landscape, top row first
    extern GLuint movie_frame(int *w, int *h);
    int mw, mh;
    GLuint mtex = movie_frame(&mw, &mh);
    static const float uv_movie[] = {0, 0, 1, 0, 0, 1, 1, 1};
    if (mtex) {
        glBindTexture(GL_TEXTURE_2D, mtex);
        glTexCoordPointer(2, GL_FLOAT, 0, uv_movie);
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    draw_menu();
    {
        extern int uikit_cursor(float *vx, float *vy, int *pressed);
        float cx, cy;
        int down;
        extern int uikit_focus(float *x, float *y, float *w, float *h);
        float fx, fy, fw, fh;
        if (uikit_focus(&fx, &fy, &fw, &fh)) { // D-pad menu focus (uikit.c): yellow frame around the button
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            const float t = 4;
            fill_rect(fx - t, fy - t, fw + 2 * t, t, 1, 0.85f, 0.1f, 0.95f);
            fill_rect(fx - t, fy + fh, fw + 2 * t, t, 1, 0.85f, 0.1f, 0.95f);
            fill_rect(fx - t, fy, t, fh, 1, 0.85f, 0.1f, 0.95f);
            fill_rect(fx + fw, fy, t, fh, 1, 0.85f, 0.1f, 0.95f);
            glDisable(GL_BLEND);
            glColor4f(1, 1, 1, 1);
        }
        if (uikit_cursor(&cx, &cy, &down)) { // virtual cursor (uikit.c): white ring, orange while pressed
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            const float r = down ? 1.0f : 1.0f, g = down ? 0.55f : 1.0f, b = down ? 0.1f : 1.0f;
            fill_rect(cx - 12, cy - 12, 24, 24, 0, 0, 0, 0.6f);
            fill_rect(cx - 10, cy - 10, 20, 20, r, g, b, 0.95f);
            fill_rect(cx - 5, cy - 5, 10, 10, 0, 0, 0, 0.8f);
            glDisable(GL_BLEND);
            glColor4f(1, 1, 1, 1);
        }
    }
    uint64_t t_swap = now_us();
    vglSwapBuffers(ime_active());
    gles_handoff();
    uint64_t t_end = now_us();
    ++frames;
    ui_targets_swap();
    {
        static int trace_at = -1;
        if (trace_at < 0) { // frame to trace: number in DATA_PATH "trace_frame.txt" (debug mode); off without it
            trace_at = 0;
            FILE *tf = fopen(DATA_PATH "trace_frame.txt", "r");
            if (tf) {
                if (fscanf(tf, "%d", &trace_at) != 1)
                    trace_at = 0;
                if (trace_at == -1)
                    trace_at = -2, auto_trace = 1; // "-1": the first frame composing textures from the screen
                // "-3": a 3D frame (the 30th frame with 80+ draws, e.g. a running match)
                fclose(tf);
            }
        }
        frames_now = frames;
        if (trace_at == -3) {
            static int big_frames;
            if (st.draws >= 80)
                big_frames++;
            trace_frame = log_debug_mode && st.draws >= 80 && big_frames == 30;
        } else if (trace_at == -2 && log_debug_mode) { // auto: record each frame, dump the first composition frame
            if (!ring_buf)
                ring_buf = malloc(RING_SIZE);
            if (ring_dump == 1) {
                ring_buf[ring_len] = 0;
                FILE *rf = fopen(DATA_PATH "trace_compose.txt", "w");
                if (rf) {
                    fputs(ring_buf, rf);
                    fclose(rf);
                }
                ring_dump = 2;
            }
            ring_len = 0;
            trace_frame = ring_dump == 2 ? 0 : 2;
        } else
            trace_frame = log_debug_mode && trace_at > 0 && frames == trace_at;
    }
    uint64_t dt = last_present ? t_end - last_present : 0;
    unsigned spins = cf_time_calls;
    cf_time_calls = 0;
    // performance summary every 300 frames (normal mode too): where the frame time goes
    {
        static uint64_t acc_dt, acc_spin, acc_swap, acc_n, acc_draws, worst;
        acc_dt += dt, acc_spin += cf_spin_us, acc_swap += t_end - t_swap, acc_draws += st.draws, acc_n++;
        if (dt > worst)
            worst = dt;
        cf_spin_us = 0;
        if (acc_n >= 300) {
            uint64_t avg = acc_dt / acc_n, spin = acc_spin / acc_n, swap = acc_swap / acc_n;
            l_info("PERF: %.1f fps | frame %.1f ms (worst %.1f) = work %.1f + GPU wait %.1f + idle %.1f | %u draws",
                   avg ? 1e6 / avg : 0.0, avg / 1000.0, worst / 1000.0,
                   (avg > spin + swap ? avg - spin - swap : 0) / 1000.0, swap / 1000.0, spin / 1000.0,
                   (unsigned)(acc_draws / acc_n));
            l_info("PROF per frame: update %.2f ms, draw callback %.2f ms (vitaGL draws %.2f ms in %u calls), "
                   "present %.2f ms | %u GL calls, %u objc msgs, token: %u slow locks, %u yields, %u restores",
                   prof_update_us / 1000.0 / acc_n, prof_display_us / 1000.0 / acc_n, prof_draw_us / 1000.0 / acc_n,
                   (unsigned)(prof_draws / acc_n), prof_present_us / 1000.0 / acc_n, (unsigned)(prof_gl_calls / acc_n),
                   (unsigned)(prof_objc_msgs / acc_n), (unsigned)(prof_lock_slow / acc_n),
                   (unsigned)(prof_yields / acc_n), (unsigned)(prof_restores / acc_n));
            extern void macho_import_report(uint32_t frames);
            macho_import_report((uint32_t)acc_n);
            prof_update_us = prof_display_us = prof_draw_us = prof_present_us = 0;
            prof_gl_calls = prof_lock_slow = prof_yields = prof_restores = prof_draws = prof_objc_msgs = 0;
            acc_dt = acc_spin = acc_swap = acc_n = acc_draws = worst = 0;
        }
    }
    if (frames == 1 || dt > 150000 || (log_debug_mode && frames % 600 == 0))
        l_info("GL: frame %d dt=%ums (gl %ums, swap %ums) draws=%u verts=%u tex=%u (%u compressed, %uKB) "
               "timer-spins=%u | file io %u calls %ums (main thread %u calls %ums), shaders %u compiled %ums",
               frames, (unsigned)(dt / 1000), (unsigned)(st.gl_us / 1000), (unsigned)((t_end - t_swap) / 1000),
               st.draws, st.verts, st.tex_uploads, st.compressed, st.tex_bytes / 1024, spins, (unsigned)prof_io_n,
               (unsigned)(prof_io_us / 1000), (unsigned)prof_io_main_n, (unsigned)(prof_io_main_us / 1000),
               (unsigned)prof_sh_n, (unsigned)(prof_sh_us / 1000));
    prof_io_n = prof_io_us = prof_sh_n = prof_sh_us = prof_io_main_n = prof_io_main_us = 0;
    last_present = t_end;
    gles_frames_presented = frames;
    memset(&st, 0, sizeof(st));

    // restore guest state (client array pointers are re-set by the game every draw)
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_TEXTURE);
    glPopMatrix();
    glMatrixMode(mode);
    glBindFramebuffer(GL_FRAMEBUFFER, bound_fb);
    if (u1_tex || u1_tca) {
        glActiveTexture(GL_TEXTURE1);
        glClientActiveTexture(GL_TEXTURE1);
        if (u1_tex)
            glEnable(GL_TEXTURE_2D);
        if (u1_tca)
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glActiveTexture(GL_TEXTURE0);
        glClientActiveTexture(GL_TEXTURE0);
        static int n;
        if (n++ < 3)
            l_debug("GL: present: unit 1 was active (tex %d coords %d)", u1_tex, u1_tca);
    }
    glBindBuffer(GL_ARRAY_BUFFER, array_buf);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    for (int i = 0; i < NCAPS; i++)
        on[i] ? glEnable(caps[i]) : glDisable(caps[i]);
    if (!va)
        glDisableClientState(GL_VERTEX_ARRAY);
    // the loader's overlays (menu, cursor) disable the texcoord array and change blending / colour: restore all
    // (a game that enables its texcoord array once rendered everything white after the cursor appeared)
    if (tca)
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    else
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if (va)
        glEnableClientState(GL_VERTEX_ARRAY);
    glBlendFunc(blend_src, blend_dst);
    glColor4f(color[0], color[1], color[2], color[3]);
    if (ca)
        glEnableClientState(GL_COLOR_ARRAY);
    if (na)
        glEnableClientState(GL_NORMAL_ARRAY);
    // the game's client array pointers (the loader replaced vertex / texcoord ones with its screen quad)
    if (vtx_ptr.size) {
        glBindBuffer(GL_ARRAY_BUFFER, vtx_ptr.vbo);
        glVertexPointer(vtx_ptr.size, vtx_ptr.type, vtx_ptr.stride, vtx_ptr.ptr);
    }
    if (col_ptr.size) {
        glBindBuffer(GL_ARRAY_BUFFER, col_ptr.vbo);
        glColorPointer(col_ptr.size, col_ptr.type, col_ptr.stride, col_ptr.ptr);
    }
    if (nrm_ptr.size) {
        glBindBuffer(GL_ARRAY_BUFFER, nrm_ptr.vbo);
        glNormalPointer(nrm_ptr.type, nrm_ptr.stride, nrm_ptr.ptr);
    }
    for (int u = 0; u < 2; u++)
        if (tc_ptr[u].size) {
            glClientActiveTexture(GL_TEXTURE0 + u);
            glBindBuffer(GL_ARRAY_BUFFER, tc_ptr[u].vbo);
            glTexCoordPointer(tc_ptr[u].size, tc_ptr[u].type, tc_ptr[u].stride, tc_ptr[u].ptr);
        }
    glBindBuffer(GL_ARRAY_BUFFER, array_buf);
    glActiveTexture(active);
    glClientActiveTexture(client_active);
}

// ---------------------------------------------------------------- debug: car reflection texcoords
// In debug mode, records which buffer feeds texture unit 1 (the EnvMap reflection) and logs a summary
// (min/max of u and v) of what the game uploads into it with glBufferData.
static GLuint dbg_array_buf, dbg_unit1_buf[16];
static int dbg_client_unit;
// Units >= 2 (NBA JAM selects GL_TEXTURE2 for an unused light map) do not exist here: while one is active,
// texture binds and GL_TEXTURE_2D enables are dropped instead of landing on unit 0.
static int extra_unit_active;
static void d_glActiveTexture(GLenum u) {
    TRACE_GL("ActiveTexture %u", u - GL_TEXTURE0);
    dbg_active_unit = u - GL_TEXTURE0;
    if (gles_api == 2) { // real texture units (GLSL samplers)
        extra_unit_active = 0;
        cur_active_unit = 0;
        glActiveTexture(u);
        return;
    }
    extra_unit_active = (u - GL_TEXTURE0) >= 2;
    if (extra_unit_active)
        return;
    cur_active_unit = (u - GL_TEXTURE0) & 1;
    // vitaGL stays on unit 0: its fixed-function unit 1 corrupts unit 0 (NBA JAM draws with unit 1 left active,
    // the menu came out white). Unit 1 is emulated: bind/enable/env recorded, drawn as a second pass.
}
static void d_glBindTexture(GLenum target, GLuint tex) {
    TRACE_GL("BindTexture %u", tex);
    if (extra_unit_active)
        return;
    dbg_bound_tex[dbg_active_unit & 1] = tex;
    bound_tex_unit[cur_active_unit] = tex;
    if (log_debug_mode && dbg_active_unit == 1 && tex) {
        static GLuint seen[16];
        int known = 0;
        for (int i = 0; i < 16; i++)
            if (seen[i] == tex)
                known = 1;
        for (int i = 0; i < 16 && !known; i++)
            if (!seen[i]) {
                seen[i] = tex;
                dbg_tex *t = dbg_tex_slot(tex), *b = dbg_tex_slot(dbg_bound_tex[0]);
                l_debug("GL: unit1 binds texture %u: fmt 0x%X %dx%d avg RGB (%d,%d,%d) | unit0 = %u fmt 0x%X %dx%d avg RGB "
                        "(%d,%d,%d)",
                        tex, t->fmt, t->w, t->h, t->r, t->g, t->b, dbg_bound_tex[0], b->fmt, b->w, b->h, b->r, b->g, b->b);
                break;
            }
    }
    if (gles_api == 2) {
        es2_bound[dbg_active_unit & 7] = tex;
        bound_tex_unit[0] = es2_bound[0];
        glBindTexture(target, tex);
        return;
    }
    if (cur_active_unit == 1)
        return; // emulated unit (mt_second_pass binds it on unit 0)
    glBindTexture(target, tex);
}
static void d_glEnable(GLenum cap) {
    TRACE_GL("Enable 0x%04X", cap);
    if (cap == GL_SCISSOR_TEST)
        scissor_on = 1;
    if (cap == GL_TEXTURE_2D && (extra_unit_active || cur_active_unit == 1)) {
        // unit 1 is emulated (two passes, see tex2d_unit1): vitaGL's own unit 1 corrupts unit 0
        if (!extra_unit_active)
            tex2d_unit1 = 1;
        return;
    }
    glEnable(cap);
}
static void d_glDisable(GLenum cap) {
    TRACE_GL("Disable 0x%04X", cap);
    if (cap == GL_SCISSOR_TEST)
        scissor_on = 0;
    if (cap == GL_TEXTURE_2D && (extra_unit_active || cur_active_unit == 1)) {
        if (!extra_unit_active)
            tex2d_unit1 = 0;
        return;
    }
    glDisable(cap);
}
static void d_glClientActiveTexture(GLenum u) {
    dbg_client_unit = u - GL_TEXTURE0;
    cur_client_unit = (u - GL_TEXTURE0) & 1;
    glClientActiveTexture(u);
}
static int gl_is_bg(void);
static void d_glBindBuffer(GLenum target, GLuint b) {
    if (gl_is_bg()) {
        if (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER)
            *bg_buf_slot(target) = b;
        glBindBuffer(target, b);
        return;
    }
    if (target == GL_ARRAY_BUFFER)
        dbg_array_buf = b, cur_array_buf = b;
    else if (target == GL_ELEMENT_ARRAY_BUFFER)
        cur_element_buf = b;
    glBindBuffer(target, b);
}
// debug: each distinct client array format once
static void log_array_format(const char *what, GLint size, GLenum type, GLsizei stride) {
    if (!log_debug_mode)
        return;
    static uint32_t seen[64];
    static int nseen;
    uint32_t key = (uint32_t)what[0] << 24 ^ (uint32_t)size << 20 ^ (type & 0xFFFF) << 4 ^ (stride & 0xF);
    for (int i = 0; i < nseen; i++)
        if (seen[i] == key)
            return;
    if (nseen < 64)
        seen[nseen++] = key;
    l_debug("GL: %s size %d type 0x%04X stride %d", what, size, type, stride);
}
static void d_glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *ptr) {
    trace_vptr = ptr, trace_vstride = stride ? stride : size * 4;
    vtx_ptr = (texcoord_ptr){size, type, stride, ptr, cur_array_buf};
    log_array_format("vertex", size, type, stride);
    TRACE_GL("VertexPointer size %d stride %d ptr %p vbo %u", size, stride, ptr, cur_array_buf);
    glVertexPointer(size, type, stride, ptr);
}
static void d_glColorPointer(GLint size, GLenum type, GLsizei stride, const void *ptr) {
    col_ptr = (texcoord_ptr){size, type, stride, ptr, cur_array_buf};
    log_array_format("color", size, type, stride);
    glColorPointer(size, type, stride, ptr);
}
static void d_glNormalPointer(GLenum type, GLsizei stride, const void *ptr) {
    nrm_ptr = (texcoord_ptr){3, type, stride, ptr, cur_array_buf};
    log_array_format("normal", 3, type, stride);
    glNormalPointer(type, stride, ptr);
}
static void d_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *ptr) {
    tc_ptr[cur_client_unit] = (texcoord_ptr){size, type, stride, ptr, cur_array_buf};
    log_array_format(cur_client_unit ? "texcoord1" : "texcoord0", size, type, stride);
    if (log_debug_mode && dbg_client_unit == 1) {
        static int logged;
        int known = 0;
        for (int i = 0; i < 16; i++)
            if (dbg_unit1_buf[i] == dbg_array_buf)
                known = 1;
        for (int i = 0; i < 16 && !known; i++)
            if (!dbg_unit1_buf[i]) {
                dbg_unit1_buf[i] = dbg_array_buf;
                break;
            }
        if (logged++ < 6)
            l_debug("GL: unit1 texcoords size=%d type=0x%X stride=%d ptr=%p vbo=%u", size, type, stride, ptr,
                    dbg_array_buf);
    }
    glTexCoordPointer(size, type, stride, ptr);
}
// With no buffer bound, GLES just raises GL_INVALID_OPERATION; vitaGL dereferences NULL (data abort on the
// console). The game does this, e.g. NModel::retransferUV for car parts that have no reflection buffer.
static int no_buffer_bound(GLenum target) {
    return (target == GL_ARRAY_BUFFER && !cur_array_buf) || (target == GL_ELEMENT_ARRAY_BUFFER && !cur_element_buf);
}
static void shadow_on_buffer_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data);
static void shadow_on_buffer_data(GLenum target, GLsizeiptr size, const void *data);
static void d_glBufferSubData(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
    shadow_on_buffer_subdata(target, off, size, data);
    TRACE_GL("BufferSubData 0x%X off %d size %d (vbo %u ibo %u)", target, (int)off, (int)size, cur_array_buf, cur_element_buf);
    if (no_buffer_bound(target))
        return;
    glBufferSubData(target, off, size, data);
}
static void d_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    TRACE_GL("BufferData 0x%X size %d data %p (vbo %u ibo %u)", target, (int)size, data, cur_array_buf, cur_element_buf);
    if (no_buffer_bound(target)) {
        static int warned;
        if (!warned++)
            l_warn("GL: glBufferData with no buffer bound (target 0x%X) ignored", target);
        return;
    }
    if (log_debug_mode && target == GL_ARRAY_BUFFER && data && size >= 8) {
        for (int i = 0; i < 16; i++)
            if (dbg_unit1_buf[i] && dbg_unit1_buf[i] == dbg_array_buf) {
                static int logged;
                if (logged++ < 12) {
                    const float *f = data;
                    int n = size / 8;
                    float umin = 1e9, umax = -1e9, vmin = 1e9, vmax = -1e9;
                    for (int k = 0; k < n; k++) {
                        umin = f[k * 2] < umin ? f[k * 2] : umin, umax = f[k * 2] > umax ? f[k * 2] : umax;
                        vmin = f[k * 2 + 1] < vmin ? f[k * 2 + 1] : vmin, vmax = f[k * 2 + 1] > vmax ? f[k * 2 + 1] : vmax;
                    }
                    l_debug("GL: unit1 vbo %u upload %d verts u[%.3f..%.3f] v[%.3f..%.3f] first=(%.3f,%.3f) usage=0x%X",
                            dbg_array_buf, n, umin, umax, vmin, vmax, f[0], f[1], usage);
                }
                break;
            }
    }
    shadow_on_buffer_data(target, size, data);
    glBufferData(target, size, data, usage);
}


// ---------------------------------------------------------------- import table

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#undef D
#define D(name) {"_" #name, (uintptr_t)(name), 0}


// ---------------------------------------------------------------- GL from several threads
// vitaGL has ONE context, but games load textures on a second thread with a shared EAGLContext (NBA JAM:
// [AppDelegate threadRunner:]). Binding state is global, so the loader thread's glBindTexture + glTexImage2D could
// upload into whatever the main thread had bound at that moment, e.g. the screen texture while presenting (black
// screen, "screen texture storage moved"). Now a secondary thread's glBindTexture is only recorded for that thread,
// and its texture calls run under gl_mtx with its own texture bound on unit 0, restoring the main thread's state.
// The main thread takes gl_mtx for binds, draws and the present.
static struct {
    SceUID tid;
    GLuint tex;
} bg_bind[16];
static int gl_is_bg(void) { return gl_main_tid && sceKernelGetThreadId() != gl_main_tid; }
static GLuint *bg_slot(void) {
    SceUID me = sceKernelGetThreadId();
    for (int i = 0; i < 16; i++)
        if (bg_bind[i].tid == me)
            return &bg_bind[i].tex;
    for (int i = 0; i < 16; i++)
        if (__sync_bool_compare_and_swap(&bg_bind[i].tid, 0, me))
            return &bg_bind[i].tex;
    static GLuint spare;
    return &spare;
}
static struct {
    int bg, u1, unit, dbg_unit;
    GLuint tex0, dbg_tex0;
} gl_saved;
// GL token: one thread at a time inside vitaGL. Recursive per owner; a thread that blocks (sleep, semaphore, mutex,
// vsync) gives it up completely (gles_yield_begin/end), so a loader thread holding a GL context for seconds never
// deadlocks the main thread and both make progress. When the main thread gets it back after another thread used GL,
// its bindings are restored (the loader thread's glBindBuffer/glBindTexture changed vitaGL's global state).
static volatile SceUID gl_owner;
static int gl_depth, gl_dirty_for_main;
static volatile int gl_waiters; // threads blocked in gl_lock / gles_yield_end
static void gl_on_acquire(SceUID me) {
    if (me != gl_main_tid) {
        gl_dirty_for_main = 1;
        glBindBuffer(GL_ARRAY_BUFFER, bound_buffer(GL_ARRAY_BUFFER)); // this thread's own bindings
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, bound_buffer(GL_ELEMENT_ARRAY_BUFFER));
        return;
    }
    if (!gl_dirty_for_main)
        return;
    gl_dirty_for_main = 0;
    prof_restores++;
    if (gles_api == 2) {
        for (int u = 7; u >= 0; u--) {
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(GL_TEXTURE_2D, es2_bound[u]);
        }
        glActiveTexture(GL_TEXTURE0 + dbg_active_unit);
        glUseProgram(es2_program);
    } else {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, bound_tex_unit[0]);
    }
    glBindBuffer(GL_ARRAY_BUFFER, cur_array_buf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, cur_element_buf);
    if (bound_fb)
        glBindFramebuffer(GL_FRAMEBUFFER, bound_fb);
}
static void gl_lock(void) {
    SceUID me = sceKernelGetThreadId();
    prof_gl_calls++;
    if (gl_owner == me) {
        gl_depth++;
        return;
    }
    prof_lock_slow++;
    __sync_add_and_fetch(&gl_waiters, 1);
    pthread_mutex_lock(&gl_mtx);
    __sync_sub_and_fetch(&gl_waiters, 1);
    gl_owner = me;
    gl_depth = 1;
    gl_on_acquire(me);
}
static void gl_unlock(void) {
    if (gl_owner != sceKernelGetThreadId())
        return;
    if (--gl_depth > 0)
        return;
    gl_owner = 0;
    pthread_mutex_unlock(&gl_mtx);
}
void gles_token_report(void) {
    l_warn("GL token: owner 0x%X depth %d waiters %d (main 0x%X)", (unsigned)gl_owner, gl_depth, gl_waiters,
           (unsigned)gl_main_tid);
}
int gles_yield_begin(void) {
    if (!gl_main_tid || gl_owner != sceKernelGetThreadId())
        return 0;
    prof_yields++;
    int d = gl_depth;
    gl_depth = 0;
    gl_owner = 0;
    pthread_mutex_unlock(&gl_mtx);
    return d;
}
void gles_yield_end(int d) {
    if (d <= 0)
        return;
    SceUID me = sceKernelGetThreadId();
    __sync_add_and_fetch(&gl_waiters, 1);
    pthread_mutex_lock(&gl_mtx);
    __sync_sub_and_fetch(&gl_waiters, 1);
    gl_owner = me;
    gl_depth = d;
    gl_on_acquire(me);
}
// After each presented frame: if another thread waits for GL, give it the token (it keeps it until it blocks or
// releases its context; the main thread waits meanwhile, like a loading screen that stops while assets load).
static void gles_handoff(void) {
    if (!gl_waiters)
        return;
    int d = gles_yield_begin();
    sceKernelDelayThread(1000);
    gles_yield_end(d);
}
// [EAGLContext setCurrentContext:] on a secondary thread: holding a context = holding the token.
static struct {
    SceUID tid;
    int held;
} ctx_hold[16];
void gles_context_current(int has_ctx) {
    SceUID me = sceKernelGetThreadId();
    if (me == gl_main_tid)
        return;
    int i, f = -1;
    for (i = 0; i < 16; i++) {
        if (ctx_hold[i].tid == me)
            break;
        if (!ctx_hold[i].tid && f < 0)
            f = i;
    }
    if (i == 16) {
        if (!has_ctx || f < 0)
            return;
        i = f;
        ctx_hold[i].tid = me;
    }
    if (has_ctx && !ctx_hold[i].held) {
        gl_lock();
        ctx_hold[i].held = 1;
    } else if (!has_ctx && ctx_hold[i].held) {
        gl_unlock();
        ctx_hold[i].held = 0;
        ctx_hold[i].tid = 0;
    }
}
void gles_thread_exit(void) { // a secondary thread ends: drop the token if it still has it
    gles_context_current(0);
    if (gl_owner == sceKernelGetThreadId()) {
        gl_depth = 1;
        gl_unlock();
    }
}
// Locks; on a secondary thread also binds that thread's texture on unit 0 (bg_end restores the main thread's).
static void bg_begin(void) {
    gl_lock();
    gl_saved.bg = gl_is_bg();
    gl_saved.u1 = 0;
    if (!gl_saved.bg) {
        if (cur_active_unit == 1 && !extra_unit_active) { // texture call on the emulated unit 1
            gl_saved.u1 = 1;
            glBindTexture(GL_TEXTURE_2D, bound_tex_unit[1]);
        }
        return;
    }
    gl_saved.unit = cur_active_unit;
    gl_saved.dbg_unit = dbg_active_unit;
    gl_saved.tex0 = bound_tex_unit[0];
    gl_saved.dbg_tex0 = dbg_bound_tex[0];
    GLuint own = *bg_slot();
    if (gles_api == 2 && gl_saved.dbg_unit != 0)
        glActiveTexture(GL_TEXTURE0);
    cur_active_unit = dbg_active_unit = 0;
    bound_tex_unit[0] = dbg_bound_tex[0] = own;
    glBindTexture(GL_TEXTURE_2D, own);
}
static void bg_end(void) {
    if (gl_saved.u1) {
        glBindTexture(GL_TEXTURE_2D, bound_tex_unit[0]);
        gl_saved.u1 = 0;
    }
    if (gl_saved.bg) {
        glBindTexture(GL_TEXTURE_2D, gl_saved.tex0);
        bound_tex_unit[0] = gl_saved.tex0;
        dbg_bound_tex[0] = gl_saved.dbg_tex0;
        cur_active_unit = gl_saved.unit;
        dbg_active_unit = gl_saved.dbg_unit;
        if (gles_api == 2 && dbg_active_unit != 0)
            glActiveTexture(GL_TEXTURE0 + dbg_active_unit);
        gl_saved.bg = 0;
    }
    gl_unlock();
}
void gles_present(void) {
    uint64_t prof_t0 = sceKernelGetProcessTimeWide();
    gl_lock();
    if (gles_api == 2) {
        glUseProgram(0); // the loader's quad uses the fixed-function pipeline
        glActiveTexture(GL_TEXTURE0);
    }
    gles_present_impl();
    if (gles_api == 2) {
        glUseProgram(es2_program);
        glActiveTexture(GL_TEXTURE0 + dbg_active_unit);
    }
    gl_unlock();
    prof_present_us += sceKernelGetProcessTimeWide() - prof_t0;
}
static void t_glBlendFunc(GLenum a, GLenum b) {
    TRACE_GL("BlendFunc 0x%X 0x%X", a, b);
    glBlendFunc(a, b);
}
static void t_glTexEnvi(GLenum t, GLenum p, GLint v) {
    TRACE_GL("TexEnvi 0x%X 0x%X 0x%X", t, p, v);
    if (cur_active_unit == 1) {
        if (t == GL_TEXTURE_ENV && p == GL_TEXTURE_ENV_MODE)
            unit1_env = v;
        return;
    }
    glTexEnvi(t, p, v);
}
static void m_glBindTexture(GLenum target, GLuint tex) {
    if (gl_is_bg()) {
        *bg_slot() = tex;
        return;
    }
    gl_lock();
    d_glBindTexture(target, tex);
    gl_unlock();
}
static void m_glActiveTexture(GLenum u) {
    {
    }
    if (gl_is_bg())
        return; // secondary threads always work on unit 0 (bg_begin)
    gl_lock();
    d_glActiveTexture(u);
    gl_unlock();
}
static void m_glDrawArrays(GLenum m, GLint first, GLsizei n);
static void m_glDrawElements(GLenum m, GLsizei n, GLenum type, const void *idx);
static void pf_glDrawArrays(GLenum m, GLint first, GLsizei n) {
    uint64_t t = sceKernelGetProcessTimeWide();
    m_glDrawArrays(m, first, n);
    prof_draw_us += sceKernelGetProcessTimeWide() - t, prof_draws++;
}
static void pf_glDrawElements(GLenum m, GLsizei n, GLenum type, const void *idx) {
    uint64_t t = sceKernelGetProcessTimeWide();
    m_glDrawElements(m, n, type, idx);
    prof_draw_us += sceKernelGetProcessTimeWide() - t, prof_draws++;
}
static void m_glDrawArrays(GLenum m, GLint first, GLsizei n) {
    gl_lock();
    p_glDrawArrays(m, first, n);
    gl_unlock();
}
static void m_glDrawElements(GLenum m, GLsizei n, GLenum type, const void *idx) {
    gl_lock();
    p_glDrawElements(m, n, type, idx);
    gl_unlock();
}
static void m_glTexImage2D(GLenum t, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty,
                           const void *px) {
    bg_begin();
    if (l == 0)
        l_debug("GL: TexImage2D %dx%d fmt 0x%X into tex %u (%s thread)", w, h, f, bound_tex_unit[0],
                gl_saved.bg ? "loader" : "main");
    p_glTexImage2D(t, l, ifmt, w, h, b, f, ty, px);
    bg_end();
}
static void m_glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty,
                              const void *px) {
    bg_begin();
    p_glTexSubImage2D(t, l, x, y, w, h, f, ty, px);
    bg_end();
}
static void m_glCompressedTexImage2D(GLenum t, GLint l, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz,
                                     const void *data) {
    bg_begin();
    if (l == 0)
        l_debug("GL: CompressedTexImage2D %dx%d fmt 0x%X into tex %u (%s thread)", w, h, fmt, bound_tex_unit[0],
                gl_saved.bg ? "loader" : "main");
    p_glCompressedTexImage2D(t, l, fmt, w, h, b, sz, data);
    bg_end();
}
static void m_glTexParameteri(GLenum t, GLenum p, GLint v) {
    bg_begin();
    t_glTexParameteri(t, p, v);
    bg_end();
}
SOFTFP static void m_glTexParameterf(GLenum t, GLenum p, float v) {
    bg_begin();
    t_glTexParameteri(t, p, (GLint)v);
    bg_end();
}
static void m_glTexParameterx(GLenum t, GLenum p, GLint v) {
    bg_begin();
    glTexParameterx(t, p, v);
    bg_end();
}
static void m_glGenTextures(GLsizei n, GLuint *ids) {
    gl_lock();
    d_glGenTextures(n, ids);
    gl_unlock();
}
static void m_glDeleteTextures(GLsizei n, const GLuint *ids) {
    gl_lock();
    d_glDeleteTextures(n, ids);
    gl_unlock();
}

// ---------------------------------------------------------------- GLES 2 (the game's GLSL renderer)
static void m_glUseProgram(GLuint p) {
    gl_lock();
    if (!gl_is_bg())
        es2_program = p;
    glUseProgram(p);
    gl_unlock();
}
SOFTFP static void g_glUniform1f(GLint loc, float v) { glUniform1f(loc, v); }
static void g_glShaderSource(GLuint sh, GLsizei n, const GLchar *const *src, const GLint *len) {
    static int logged;
    if (logged++ < 4 && n > 0 && src && src[0]) {
        char head[160];
        snprintf(head, sizeof(head), "%s", src[0]);
        for (char *c = head; *c; c++)
            if (*c == '\n' || *c == '\r')
                *c = ' ';
        l_info("GL: shader %u source: %.150s", sh, head);
    }
    glShaderSource(sh, n, src, len);
}
static void g_glGetShaderiv(GLuint sh, GLenum pname, GLint *v) {
    glGetShaderiv(sh, pname, v);
    if (pname == GL_COMPILE_STATUS && v && !*v) {
        char log[512] = "";
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        l_error("GL: shader %u failed to compile: %s", sh, log);
    }
}
static void g_glGetProgramiv(GLuint pr, GLenum pname, GLint *v) {
    glGetProgramiv(pr, pname, v);
    if (pname == GL_LINK_STATUS && v && !*v) {
        char log[512] = "";
        glGetProgramInfoLog(pr, sizeof(log), NULL, log);
        l_error("GL: program %u failed to link: %s", pr, log);
    }
}

static void p_glCompileShader(GLuint sh) {
    uint64_t t = sceKernelGetProcessTimeWide();
    glCompileShader(sh);
    prof_sh_us += sceKernelGetProcessTimeWide() - t, prof_sh_n++;
}
static void p_glLinkProgram(GLuint p) {
    uint64_t t = sceKernelGetProcessTimeWide();
    glLinkProgram(p);
    prof_sh_us += sceKernelGetProcessTimeWide() - t;
}
const import_entry gles_imports[] = {
    F(glUseProgram, m_glUseProgram), F(glUniform1f, g_glUniform1f), F(glShaderSource, g_glShaderSource),
    F(glGetShaderiv, g_glGetShaderiv), F(glGetProgramiv, g_glGetProgramiv), D(glAttachShader),
    D(glBindAttribLocation), F(glCompileShader, p_glCompileShader), D(glCreateProgram), D(glCreateShader), D(glDeleteProgram),
    D(glDeleteShader), D(glDisableVertexAttribArray), D(glEnableVertexAttribArray), D(glGetUniformLocation),
    F(glLinkProgram, p_glLinkProgram), D(glUniform1fv), D(glUniform1i), D(glUniform3fv), D(glUniform4fv), D(glUniformMatrix4fv),
    D(glVertexAttribPointer), D(glGetAttribLocation), D(glUniform2fv), D(glUniform1iv), D(glUniformMatrix3fv),
    // straight vitaGL (integer/pointer arguments only)
    {"_glActiveTexture", (uintptr_t)m_glActiveTexture, 0}, {"_glBindTexture", (uintptr_t)m_glBindTexture, 0}, F(glBlendFunc, t_glBlendFunc), F(glClear, t_glClear), {"_glClientActiveTexture", (uintptr_t)d_glClientActiveTexture, 0},
    F(glColorMask, t_glColorMask), {"_glColorPointer", (uintptr_t)d_glColorPointer, 0},  F(glDeleteTextures, m_glDeleteTextures), D(glDepthFunc),
    F(glDepthMask, t_glDepthMask), {"_glDisable", (uintptr_t)d_glDisable, 0}, D(glDisableClientState),   {"_glEnable", (uintptr_t)d_glEnable, 0},
    D(glEnableClientState), F(glFlush, t_glFlush), D(glFrontFace), F(glGenTextures, m_glGenTextures), F(glIsTexture, d_glIsTexture), F(glLoadIdentity, t_glLoadIdentity), F(glLoadMatrixf, t_glLoadMatrixf),
    {"_glViewport", (uintptr_t)g_glViewport, 0}, {"_glScissor", (uintptr_t)g_glScissor, 0},
    F(glMatrixMode, t_glMatrixMode), {"_glTexCoordPointer", (uintptr_t)d_glTexCoordPointer, 0},  
    {"_glVertexPointer", (uintptr_t)d_glVertexPointer, 0}, {"_glBindBuffer", (uintptr_t)d_glBindBuffer, 0}, {"_glBufferData", (uintptr_t)d_glBufferData, 0}, {"_glBufferSubData", (uintptr_t)d_glBufferSubData, 0}, D(glGenBuffers),
    F(glDeleteBuffers, d_glDeleteBuffers), F(glPushMatrix, t_glPushMatrix), F(glPopMatrix, t_glPopMatrix), F(glMultMatrixf, t_glMultMatrixf), {"_glNormalPointer", (uintptr_t)d_glNormalPointer, 0},
    F(glTexEnvi, t_glTexEnvi), F(glTexParameteri, m_glTexParameteri), F(glPixelStorei, g_glPixelStorei), D(glCullFace), D(glShadeModel), D(glHint),
    F(glGetError, g_glGetError), D(glIsEnabled), F(glReadPixels, t_glReadPixels), F(glFinish, t_glFinish), F(glStencilFunc, t_glStencilFunc), D(glStencilOp),
    D(glStencilMask), D(glClearStencil), D(glLineWidth),
    F(glGetIntegerv, g_glGetIntegerv),
    F(glCopyTexSubImage2D, g_glCopyTexSubImage2D), F(glCopyTexImage2D, g_glCopyTexImage2D),
    F(glDrawArrays, pf_glDrawArrays), F(glDrawElements, pf_glDrawElements), F(glTexImage2D, m_glTexImage2D),
    F(glTexSubImage2D, m_glTexSubImage2D), F(glCompressedTexImage2D, m_glCompressedTexImage2D),
    // softfp
    F(glClearColor, g_glClearColor), F(glColor4f, g_glColor4f), F(glDepthRangef, g_glDepthRangef),
    F(glTexEnvf, g_glTexEnvf), F(glTexParameterf, m_glTexParameterf), F(glTranslatef, g_glTranslatef),
    F(glAlphaFunc, g_glAlphaFunc), F(glBlendEquationOES, g_glBlendEquationOES),
    F(glRotatef, g_glRotatef), F(glScalef, g_glScalef), F(glOrthof, g_glOrthof), F(glFogf, g_glFogf),
    F(glPolygonOffset, g_glPolygonOffset), F(glMaterialf, g_glMaterialf), F(glLightf, g_glLightf),
    F(glLightModelf, g_glLightModelf), D(glLightfv), D(glMaterialfv), D(glLightModelfv), D(glGetString),
    // pointer / integer / fixed-point arguments
    D(glColor4ub), F(glGetFloatv, g_glGetFloatv), D(glFogfv), D(glFogx), D(glFogi), D(glClearColorx), D(glTexEnvx),
    F(glTexParameterx, m_glTexParameterx), D(glColor4x), D(glTranslatex),
    F(glMapBufferOES, g_glMapBufferOES), F(glUnmapBufferOES, g_glUnmapBufferOES),
    F(glMatrixIndexPointerOES, g_gl_unsupported_palette), F(glWeightPointerOES, g_gl_unsupported_palette),
    F(glCurrentPaletteMatrixOES, g_gl_unsupported_palette), F(glCompressedTexSubImage2D, g_glCompressedTexSubImage2D),
    // OES framebuffer objects
    F(glGenFramebuffersOES, g_glGenFramebuffersOES), F(glDeleteFramebuffersOES, g_glDeleteFramebuffersOES),
    F(glBindFramebufferOES, g_glBindFramebufferOES), F(glGenRenderbuffersOES, g_glGenRenderbuffersOES),
    F(glDeleteRenderbuffersOES, g_glDeleteRenderbuffersOES), F(glBindRenderbufferOES, g_glBindRenderbufferOES),
    F(glRenderbufferStorageOES, g_glRenderbufferStorageOES),
    F(glRenderbufferStorageMultisampleAPPLE, g_glRenderbufferStorageMultisampleAPPLE),
    F(glFramebufferRenderbufferOES, g_glFramebufferRenderbufferOES),
    F(glFramebufferTexture2DOES, g_glFramebufferTexture2DOES),
    F(glCheckFramebufferStatusOES, g_glCheckFramebufferStatusOES),
    F(glGetRenderbufferParameterivOES, g_glGetRenderbufferParameterivOES),
    F(glDiscardFramebufferEXT, g_glDiscardFramebufferEXT),
    F(glResolveMultisampleFramebufferAPPLE, g_glResolveMultisampleFramebufferAPPLE),
    // core (GLES 2) names of the same calls: engines that ship ES1 and ES2 renderers (e.g. EA/Bight, NBA JAM)
    // call these unsuffixed names from the ES1 path too; on iOS both resolve to the same driver functions.
    F(glGenFramebuffers, g_glGenFramebuffersOES), F(glDeleteFramebuffers, g_glDeleteFramebuffersOES),
    F(glBindFramebuffer, g_glBindFramebufferOES), F(glGenRenderbuffers, g_glGenRenderbuffersOES),
    F(glDeleteRenderbuffers, g_glDeleteRenderbuffersOES), F(glBindRenderbuffer, g_glBindRenderbufferOES),
    F(glRenderbufferStorage, g_glRenderbufferStorageOES),
    F(glFramebufferRenderbuffer, g_glFramebufferRenderbufferOES),
    F(glFramebufferTexture2D, g_glFramebufferTexture2DOES),
    F(glCheckFramebufferStatus, g_glCheckFramebufferStatusOES),
    F(glGetRenderbufferParameteriv, g_glGetRenderbufferParameterivOES),
};
const int gles_imports_count = sizeof(gles_imports) / sizeof(gles_imports[0]);
