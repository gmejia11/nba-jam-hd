/**
 * @file movie.c
 * @brief Movie playback for MPMoviePlayerController with sceAvPlayer (hardware H.264 + AAC).
 * @details Video frames come out as NV12 and are uploaded as a vitaGL YUV texture (converted by the GPU);
 *          gles_present() draws that texture instead of the game image while a movie is active.
 *          Audio frames go to their own sceAudioOut port on a dedicated thread.
 */
#include <malloc.h>
#include <stdint.h>
#include <string.h>

#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/gxm.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/touch.h>
#include <vitaGL.h>

#include "log.h"

static SceAvPlayerHandle player;
static volatile int active, audio_run;
static SceUID audio_thread = -1;
static GLuint frame_tex;
static int frame_w, frame_h, have_frame;
static uint32_t prev_buttons;
static int prev_touch;

// ---- memory callbacks: generic data from the heap, video frames from CDRAM (written by the decoder)
static void *mem_alloc(void *p, uint32_t align, uint32_t size) {
    void *r = memalign(align < 16 ? 16 : align, size);
    if (!r || size >= 256 * 1024)
        l_info("movie: alloc %u bytes (align %u) -> %p", size, align, r);
    return r;
}
static void mem_free(void *p, void *ptr) { free(ptr); }
// The codec engine needs CDRAM for its buffers, but vitaGL takes nearly all of it at start-up, so
// movie_reserve_memory() (called before gles_init) keeps 16 MB aside; it is released when a movie starts.
#define MOVIE_POOL_SIZE (16 * 1024 * 1024)
static SceUID pool_block = -1;
static uint8_t *pool_base;

void movie_reserve_memory(void) {
    pool_block = sceKernelAllocMemBlock("movie_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, MOVIE_POOL_SIZE, NULL);
    if (pool_block >= 0)
        sceKernelGetMemBlockBase(pool_block, (void **)&pool_base);
    l_info("movie: reserved %u KB of CDRAM for video frames (0x%08X)", MOVIE_POOL_SIZE / 1024, pool_block);
}

// Each decoder buffer gets its own CDRAM block with the alignment enforced by the kernel (the codec engine
// checks physical alignment, e.g. 1 MB for its 5 MB work area), mapped for sceGxm, as in Rinnegatamante's
// Vita ports. The start-up reserve is released first so that CDRAM is free for these blocks.
static void *frame_alloc(void *p, uint32_t align, uint32_t size) {
    if (align < 256 * 1024)
        align = 256 * 1024;
    uint32_t sz = (size + align - 1) & ~(align - 1);
    SceKernelAllocMemBlockOpt opt;
    memset(&opt, 0, sizeof(opt));
    opt.size = sizeof(opt);
    opt.attr = 0x00000004; // SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT
    opt.alignment = align;
    SceUID b = sceKernelAllocMemBlock("movie_frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, &opt);
    void *base = NULL;
    if (b >= 0)
        sceKernelGetMemBlockBase(b, &base);
    int m = base ? sceGxmMapMemory(base, sz, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) : -1;
    l_info("movie: frame block %u bytes (align %u) -> %p (block 0x%08X, map 0x%08X)", sz, align, base, b, m);
    return base;
}
static void frame_free(void *p, void *ptr) {
    SceUID b = sceKernelFindMemBlockByAddr(ptr, 0);
    if (b >= 0) {
        sceGxmUnmapMemory(ptr);
        sceKernelFreeMemBlock(b);
    }
}
static void pool_release(void) {
    if (pool_block >= 0) {
        sceKernelFreeMemBlock(pool_block);
        pool_block = -1, pool_base = NULL;
    }
}

static void on_event(void *p, int32_t id, int32_t source, void *data) {
    static const char *names[] = {"?", "STOP", "READY", "PLAY", "PAUSE", "BUFFERING"};
    l_info("movie: event 0x%X (%s) source %d", id, id >= 1 && id <= 5 ? names[id] : "warning/error", source);
}

static int audio_main(SceSize args, void *argp) {
    int port = -1, rate = 0, ch = 0;
    while (audio_run) {
        SceAvPlayerFrameInfo f;
        memset(&f, 0, sizeof(f));
        if (!player || !sceAvPlayerGetAudioData(player, &f) || !f.pData) {
            sceKernelDelayThread(1000);
            continue;
        }
        int frame_ch = f.details.audio.channelCount ? f.details.audio.channelCount : 2;
        int grain = f.details.audio.size / (2 * frame_ch);
        if (grain <= 0)
            continue;
        if (port < 0 || rate != (int)f.details.audio.sampleRate || ch != frame_ch) {
            rate = f.details.audio.sampleRate, ch = frame_ch;
            int mode = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
            if (port < 0)
                port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, mode);
            else
                sceAudioOutSetConfig(port, grain, rate, mode);
            if (port >= 0) {
                int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
                sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
            }
        }
        if (port >= 0)
            sceAudioOutOutput(port, f.pData);
    }
    if (port >= 0) {
        sceAudioOutOutput(port, NULL); // drain
        sceAudioOutReleasePort(port);
    }
    return 0;
}

static void cleanup(void) {
    audio_run = 0;
    if (audio_thread >= 0) {
        sceKernelWaitThreadEnd(audio_thread, NULL, NULL);
        sceKernelDeleteThread(audio_thread);
        audio_thread = -1;
    }
    if (player) {
        sceAvPlayerStop(player);
        sceAvPlayerClose(player);
        player = 0;
    }
    active = 0;
    have_frame = 0;
}

int movie_start(const char *path) {
    static int module_loaded;
    if (!module_loaded) {
        int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
        if (r < 0) {
            l_warn("movie: sceSysmoduleLoadModule(AVPLAYER) = 0x%08X", r);
            return 0;
        }
        module_loaded = 1;
    }
    if (active)
        cleanup();
    pool_release();
    SceAvPlayerInitData init;
    memset(&init, 0, sizeof(init));
    init.memoryReplacement.allocate = mem_alloc;
    init.memoryReplacement.deallocate = mem_free;
    init.memoryReplacement.allocateTexture = frame_alloc;
    init.memoryReplacement.deallocateTexture = frame_free;
    init.eventReplacement.eventCallback = on_event;
    init.basePriority = 0xA0;
    init.numOutputVideoFrameBuffers = 2;
    init.autoStart = 1;
    player = sceAvPlayerInit(&init);
    if (!player) {
        l_warn("movie: sceAvPlayerInit failed");
        return 0;
    }
    int r = sceAvPlayerAddSource(player, path);
    if (r < 0) {
        l_warn("movie: sceAvPlayerAddSource(%s) = 0x%08X", path, r);
        sceAvPlayerClose(player);
        player = 0;
        return 0;
    }
    if (!frame_tex)
        glGenTextures(1, &frame_tex);
    active = 1, have_frame = 0;
    audio_run = 1;
    audio_thread = sceKernelCreateThread("movie_audio", audio_main, 0x10000100 - 5, 0x10000, 0, 0, NULL);
    if (audio_thread >= 0)
        sceKernelStartThread(audio_thread, 0, NULL);
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    prev_buttons = pad.buttons; // a button already held doesn't skip
    prev_touch = 1;
    l_info("movie: playing %s", path);
    return 1;
}

void movie_stop(void) {
    if (active) {
        l_info("movie: stopped");
        cleanup();
    }
}

int movie_active(void) { return active; }

// Run loop: fetch the newest video frame, handle skipping. Returns 0 once the movie has ended.
int movie_poll(void) {
    if (!active)
        return 0;
    SceAvPlayerFrameInfo f;
    memset(&f, 0, sizeof(f));
    if (sceAvPlayerGetVideoData(player, &f) && f.pData) {
        frame_w = f.details.video.width, frame_h = f.details.video.height;
        GLint prev_tex;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
        glBindTexture(GL_TEXTURE_2D, frame_tex);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, VGL_YUV420P_NV12_BT601, frame_w, frame_h, 0,
                               frame_w * frame_h * 3 / 2, f.pData);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, prev_tex);
        have_frame = 1;
    }
    // skip with Cross / Circle / START or a new touch
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t pressed = pad.buttons & ~prev_buttons;
    prev_buttons = pad.buttons;
    SceTouchData t;
    int touch = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) > 0 && t.reportNum > 0;
    int new_touch = touch && !prev_touch;
    prev_touch = touch;
    if ((pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_START)) || new_touch) {
        l_info("movie: skipped");
        cleanup();
        return 0;
    }
    if (!sceAvPlayerIsActive(player)) {
        l_info("movie: finished");
        cleanup();
        return 0;
    }
    return 1;
}

// For gles_present: the current frame texture (0 if none yet) and its size.
GLuint movie_frame(int *w, int *h) {
    if (!active || !have_frame)
        return 0;
    *w = frame_w, *h = frame_h;
    return frame_tex;
}
